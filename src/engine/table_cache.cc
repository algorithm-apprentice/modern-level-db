#include "engine/table_cache.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "base/coding_internal.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/coding.h"

namespace modern_leveldb {
namespace table_cache_detail {

bool ReuseShard::enabled(std::size_t capacity) const noexcept {
    return capacity != 0 && opens.load(std::memory_order_acquire) <= capacity;
}

void ReuseShard::RecordOpen(std::size_t capacity) noexcept {
    auto count = opens.load(std::memory_order_relaxed);
    while (count <= capacity &&
           !opens.compare_exchange_weak(count, count + 1, std::memory_order_release,
                                        std::memory_order_relaxed)) {
    }
}

void ReuseShard::RecordEvict(std::size_t capacity) noexcept {
    auto count = opens.load(std::memory_order_relaxed);
    while (count > 0 && count <= capacity &&
           !opens.compare_exchange_weak(count, count - 1, std::memory_order_release,
                                        std::memory_order_relaxed)) {
    }
}

void ReuseShard::Invalidate(std::size_t capacity) noexcept {
    CompleteInvalidation(BeginInvalidation(capacity), capacity);
}

std::uint64_t ReuseShard::BeginInvalidation(std::size_t capacity) noexcept {
    constexpr auto Terminal = std::numeric_limits<std::uint64_t>::max();
    const auto observed = generation.load(std::memory_order_relaxed);
    if (observed >= Terminal - 1) {
        opens.store(capacity + 1, std::memory_order_release);
    }
    return observed;
}

void ReuseShard::CompleteInvalidation(std::uint64_t observed, std::size_t capacity) noexcept {
    constexpr auto Terminal = std::numeric_limits<std::uint64_t>::max();
    for (;;) {
        if (observed == Terminal) {
            return;
        }
        if (generation.compare_exchange_weak(observed, observed + 1, std::memory_order_release,
                                             std::memory_order_relaxed)) {
            return;
        }
        observed = BeginInvalidation(capacity);
    }
}

}  // namespace table_cache_detail

namespace {

struct ReaderHint {
    std::weak_ptr<const std::byte> identity;
    std::uint64_t file_number = 0;
    std::uint64_t generation = 0;
    std::weak_ptr<const Table> table;
};

constexpr std::size_t HintCount = 64;
thread_local std::array<ReaderHint, HintCount> ReaderHints;

std::array<std::byte, sizeof(std::uint64_t)> CacheKey(std::uint64_t file_number) noexcept {
    std::array<std::byte, sizeof(std::uint64_t)> key{};
    EncodeFixedTrusted(std::span(key), file_number);
    return key;
}

}  // namespace

TableCache::TableCache(FileSystem& file_system, std::filesystem::path directory,
                       const InternalKeyComparator& comparator, const TableOptions& options,
                       std::size_t capacity, bool reuse_readers)
    : file_system_(&file_system),
      directory_(std::move(directory)),
      comparator_(&comparator),
      options_(options),
      capacity_(capacity) {
    if (reuse_readers) {
        tables_.emplace<SharedTables>(capacity);
    } else {
        tables_.emplace<UniqueTables>(capacity);
    }
}

Result<TableCache::Handle> TableCache::Find(std::uint64_t file_number, std::uint64_t file_size) {
    if (auto* shared = std::get_if<SharedTables>(&tables_)) {
        const auto key = CacheKey(file_number);
        auto cached = shared->tables.Lookup(key);
        if (cached.has_value()) {
            return Handle(std::move(*cached));
        }
        auto table = OpenTable(file_number, file_size, shared);
        if (!table.has_value()) {
            return std::unexpected(std::move(table).error());
        }
        TableOwner owner(std::move(*table));
        auto holder = std::make_unique<const TableOwner>(std::move(owner));
        return shared->tables.Insert(key, std::move(holder), 1)
            .transform([](SharedCache::Handle pin) { return Handle(std::move(pin)); });
    }
    return FindUnique(std::get<UniqueTables>(tables_), file_number, file_size)
        .transform([](UniqueTables::Handle pin) { return Handle(std::move(pin)); });
}

Result<TableCache::UniqueTables::Handle> TableCache::FindUnique(UniqueTables& tables,
                                                                std::uint64_t file_number,
                                                                std::uint64_t file_size) {
    const auto key = CacheKey(file_number);
    auto cached = tables.Lookup(key);
    if (cached.has_value()) {
        return std::move(*cached);
    }

    auto table = OpenTable(file_number, file_size, nullptr);
    if (!table.has_value()) {
        return std::unexpected(std::move(table).error());
    }
    // Tables have charge one, so accounting saturation would require SIZE_MAX
    // tables in one shard.
    return tables.Insert(key, std::move(*table), 1);
}

Result<TableCache::SharedTableLease> TableCache::FindSharedTable(SharedTables& shared,
                                                                 std::uint64_t file_number,
                                                                 std::uint64_t file_size) {
    ReaderHint* hint = nullptr;
    std::uint64_t generation = 0;
    const auto hash = ShardedLruCacheCore::HashKey(CacheKey(file_number));
    auto& shard = shared.reuse[ShardedLruCacheCore::ShardIndex(hash)];
    if (shard.enabled(shared.shard_capacity)) {
        generation = shard.generation.load(std::memory_order_acquire);
        const auto identity_hash = reinterpret_cast<std::uintptr_t>(shared.identity.get()) >> 4U;
        hint = &ReaderHints[(hash ^ identity_hash) & (HintCount - 1)];
        if (hint->file_number == file_number && hint->generation == generation &&
            !hint->identity.owner_before(shared.identity) &&
            !shared.identity.owner_before(hint->identity)) {
            if (auto table = hint->table.lock()) {
                return SharedTableLease{.pin = std::move(table)};
            }
        }
    }
    auto found = Find(file_number, file_size);
    if (!found.has_value()) {
        return std::unexpected(std::move(found).error());
    }
    if (hint != nullptr && shard.enabled(shared.shard_capacity) &&
        shard.generation.load(std::memory_order_acquire) == generation) {
        hint->identity = shared.identity;
        hint->file_number = file_number;
        hint->generation = generation;
        hint->table = found->shared_owner();
    }
    return SharedTableLease{.pin = std::move(*found)};
}

Result<TableLookupKind> TableCache::GetShared(SharedTables& shared, std::uint64_t file_number,
                                              std::uint64_t file_size, const LookupKey& key,
                                              std::vector<std::byte>& value,
                                              const TableReadOptions& options) {
    auto lease = FindSharedTable(shared, file_number, file_size);
    if (!lease.has_value()) {
        return std::unexpected(std::move(lease).error());
    }
    return lease->table().Get(key, value, options);
}

Status TableCache::MultiGetShared(SharedTables& shared, std::uint64_t file_number,
                                  std::uint64_t file_size, std::span<TableMultiGetItem> items,
                                  const TableReadOptions& options) {
    auto lease = FindSharedTable(shared, file_number, file_size);
    if (!lease.has_value()) {
        return std::unexpected(std::move(lease).error());
    }
    lease->table().MultiGet(items, options);
    return {};
}

Result<std::unique_ptr<Table>> TableCache::OpenTable(std::uint64_t file_number,
                                                     std::uint64_t file_size,
                                                     SharedTables* shared) {
    Result<std::unique_ptr<RandomAccessFile>> file =
        file_system_->OpenRandomAccess(TableFileName(directory_, file_number), file_size);
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    Result<std::unique_ptr<Table>> table =
        Table::Open(std::move(*file), file_size, *comparator_, options_);
    if (!table.has_value()) {
        return std::unexpected(std::move(table).error());
    }
    if (shared != nullptr) {
        const auto hash = ShardedLruCacheCore::HashKey(CacheKey(file_number));
        shared->reuse[ShardedLruCacheCore::ShardIndex(hash)].RecordOpen(shared->shard_capacity);
    }
    return table;
}

void TableCache::Evict(std::uint64_t file_number) {
    const auto key = CacheKey(file_number);
    if (auto* shared = std::get_if<SharedTables>(&tables_)) {
        const bool erased = shared->tables.Erase(key);
        const auto hash = ShardedLruCacheCore::HashKey(key);
        auto& shard = shared->reuse[ShardedLruCacheCore::ShardIndex(hash)];
        if (erased) {
            shard.RecordEvict(shared->shard_capacity);
        }
        shard.Invalidate(shared->shard_capacity);
    } else {
        std::get<UniqueTables>(tables_).Erase(key);
    }
}

}  // namespace modern_leveldb

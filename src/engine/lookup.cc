#include "engine/lookup.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/bytes_internal.h"
#include "base/result_internal.h"
#include "engine/super_version.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"

namespace modern_leveldb {
namespace {

// The decision of one source: the value or the deletion of its newest visible
// entry, or nothing if it has none.
using Decision = TableLookupKind;

Decision SearchMemTable(const MemTable& source, const LookupKey& key,
                        std::vector<std::byte>& value) {
    const MemTableLookup found = source.Lookup(key);
    if (found.kind == MemTableLookupKind::Value) {
        CopyLookupValue(found.value, value);
        return Decision::Value;
    }
    if (found.kind == MemTableLookupKind::Deletion) {
        return Decision::Deletion;
    }
    return Decision::Missing;
}

std::optional<bool> SearchMemory(const MemTable& mutable_memtable,
                                 std::span<const MemTable* const> immutable_memtables,
                                 const LookupKey& key, std::vector<std::byte>& value) {
    const Decision mutable_decision = SearchMemTable(mutable_memtable, key, value);
    if (mutable_decision != Decision::Missing) {
        return mutable_decision == Decision::Value;
    }
    for (const MemTable* source : immutable_memtables) {
        const Decision decision = SearchMemTable(*source, key, value);
        if (decision != Decision::Missing) {
            return decision == Decision::Value;
        }
    }
    return std::nullopt;
}

Result<Decision> SearchFile(TableCache& table_cache, const PinnedTableCache* pinned_tables,
                            const FileMetadata& file, const LookupKey& key,
                            std::vector<std::byte>& value, const TableReadOptions& options) {
    if (pinned_tables != nullptr) {
        Result<const Table*> pinned =
            pinned_tables->FindOrPin(table_cache, file.number, file.file_size);
        if (!pinned.has_value()) {
            return std::unexpected(std::move(pinned).error());
        }
        if (*pinned != nullptr) {
            return (*pinned)->Get(key, value, options);
        }
    }
    return table_cache.Get(file.number, file.file_size, key, value, options);
}

// A file of the version that a point read searches, at its level.
struct Candidate {
    std::uint32_t level;
    const Version::File* file;
};

SeekCharge ChargeOf(const Candidate& candidate) {
    SeekCharge charge{.level = candidate.level, .file = candidate.file};
    return charge;
}

struct PointLookup {
    TableCache& table_cache;
    const PinnedTableCache* pinned_tables;
    const LookupKey& key;
    std::vector<std::byte>& value;
    std::optional<SeekCharge>& seek;
    const TableReadOptions& options;
    std::optional<Candidate> previous;
    bool decided = false;
    bool found_value = false;

    Result<bool> Visit(const Candidate& candidate) {
        if (!seek.has_value() && previous.has_value()) {
            seek = ChargeOf(*previous);
        }
        previous = candidate;

        Result<Decision> decision =
            SearchFile(table_cache, pinned_tables, **candidate.file, key, value, options);
        if (!decision.has_value()) {
            return std::unexpected(std::move(decision).error());
        }
        if (*decision == Decision::Missing) {
            return true;
        }
        found_value = *decision == Decision::Value;
        decided = true;
        return false;
    }

    [[nodiscard]] bool result() const noexcept { return decided && found_value; }
};

struct SampledOverlap {
    std::optional<Candidate> first;
    std::size_t matches = 0;

    bool Visit(const Candidate& candidate) noexcept {
        ++matches;
        if (!first.has_value()) {
            first = candidate;
        }
        return matches < 2;
    }

    [[nodiscard]] std::optional<SeekCharge> charge() const noexcept {
        if (matches < 2) {
            return std::nullopt;
        }
        return ChargeOf(*first);
    }
};

// Returns the only file of a deeper level that may hold the key: the first one
// whose largest key is not before it, if its smallest user key is not after the
// user key.
const Version::File* LevelCandidate(std::span<const Version::File> files,
                                    const InternalKeyComparator& comparator, ByteView user_key,
                                    ByteView internal_key) {
    const auto found = std::ranges::partition_point(files, [&](const Version::File& file) {
        return comparator.Compare(file->largest.encoded(), internal_key) < 0;
    });
    if (found == files.end() ||
        comparator.user_comparator().Compare(user_key, (*found)->smallest.user_key()) < 0) {
        return nullptr;
    }
    return &*found;
}

bool UserKeyInFileRange(const FileMetadata& file, const Comparator& comparator, ByteView user_key) {
    return comparator.Compare(user_key, file.smallest.user_key()) >= 0 &&
           comparator.Compare(user_key, file.largest.user_key()) <= 0;
}

// Stack-buffered L0 candidates avoid heap allocation for normal L0 depths.
struct LevelZeroList {
    static constexpr std::size_t InlineCapacity = 16;

    std::array<const Version::File*, InlineCapacity> inline_files{};
    std::vector<const Version::File*> overflow;
    std::size_t inline_count = 0;

    void Push(const Version::File* file) {
        if (overflow.empty()) {
            if (inline_count < InlineCapacity) {
                inline_files[inline_count++] = file;
                return;
            }
            overflow.reserve(InlineCapacity * 2);
            overflow.assign(inline_files.begin(), inline_files.end());
        }
        overflow.push_back(file);
    }

    [[nodiscard]] std::span<const Version::File*> span() noexcept {
        return overflow.empty() ? std::span<const Version::File*>(inline_files.data(), inline_count)
                                : std::span<const Version::File*>(overflow);
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return overflow.empty() ? inline_count : overflow.size();
    }

    [[nodiscard]] const Version::File* operator[](std::size_t index) const noexcept {
        return overflow.empty() ? inline_files[index] : overflow[index];
    }
};

LevelZeroList LevelZeroCandidates(std::span<const Version::File> files,
                                  const Comparator& comparator, ByteView user_key) {
    LevelZeroList level0;
    for (const Version::File& file : files) {
        if (UserKeyInFileRange(*file, comparator, user_key)) {
            level0.Push(&file);
        }
    }
    // Overlapping level-0 files must be searched newest first: an older value
    // must not win over a later overwrite or deletion.
    std::ranges::sort(level0.span(), std::ranges::greater{},
                      [](const Version::File* file) { return (**file).number; });
    return level0;
}

// L0 ordering is prepared eagerly; deeper levels are selected only on advancement.
struct CandidateCursor {
    const Version& version;
    const InternalKeyComparator& comparator;
    ByteView user_key;
    ByteView internal_key;
    LevelZeroList level0;
    std::size_t level0_position = 0;
    std::uint32_t next_level = 1;

    std::optional<Candidate> NextLevelZero() {
        if (level0_position == level0.size()) {
            return std::nullopt;
        }
        return Candidate{.level = 0, .file = level0[level0_position++]};
    }

    std::optional<Candidate> NextDeeperLevel() {
        while (next_level < NumLevels) {
            const std::uint32_t level = next_level++;
            const Version::File* file =
                LevelCandidate(version.files(level), comparator, user_key, internal_key);
            if (file != nullptr) {
                return Candidate{.level = level, .file = file};
            }
        }
        return std::nullopt;
    }

    std::optional<Candidate> Next() {
        if (auto candidate = NextLevelZero(); candidate.has_value()) {
            return candidate;
        }
        return NextDeeperLevel();
    }
};

template <typename Visitor>
Status ForEachOverlapping(const Version& version, const InternalKeyComparator& comparator,
                          ByteView user_key, ByteView internal_key, Visitor&& visitor) {
    using VisitorResult = std::remove_cvref_t<std::invoke_result_t<Visitor&, const Candidate&>>;
    static_assert(std::is_same_v<VisitorResult, bool> ||
                  std::is_same_v<VisitorResult, Result<bool>>);
    CandidateCursor candidates{
        .version = version,
        .comparator = comparator,
        .user_key = user_key,
        .internal_key = internal_key,
        .level0 = LevelZeroCandidates(version.files(0), comparator.user_comparator(), user_key)};
    while (const auto candidate = candidates.Next()) {
        if constexpr (std::is_same_v<VisitorResult, bool>) {
            if (!visitor(*candidate)) {
                return {};
            }
        } else {
            Result<bool> keep_going = visitor(*candidate);
            if (!keep_going.has_value()) {
                return std::unexpected(std::move(keep_going).error());
            }
            if (!*keep_going) {
                return {};
            }
        }
    }
    return {};
}

bool Stopped(const std::atomic<bool>* stop) noexcept {
    return stop != nullptr && stop->load(std::memory_order_acquire);
}

void ApplyFileResults(const Version::File* file, std::uint32_t level, TableCache& table_cache,
                      const PinnedTableCache* pinned_tables, const TableReadOptions& options,
                      std::span<BatchLookupRequest> requests,
                      std::span<std::optional<Candidate>> previous,
                      std::span<const std::size_t> file_indices,
                      std::span<TableMultiGetItem> file_items_storage,
                      std::span<std::uint8_t> decided) {
    const Candidate candidate{.level = level, .file = file};
    const std::span<TableMultiGetItem> file_items = file_items_storage.first(file_indices.size());
    for (std::size_t j = 0; j < file_indices.size(); ++j) {
        const std::size_t idx = file_indices[j];
        if (!requests[idx].seek.has_value() && previous[idx].has_value()) {
            requests[idx].seek = ChargeOf(*previous[idx]);
        }
        previous[idx] = candidate;
        file_items[j] = TableMultiGetItem{
            .key = requests[idx].key,
            .value = requests[idx].value,
        };
    }
    Status opened;
    bool ran = false;
    if (pinned_tables != nullptr) {
        Result<const Table*> pinned =
            pinned_tables->FindOrPin(table_cache, (**file).number, (**file).file_size);
        if (!pinned.has_value()) {
            opened = std::unexpected(std::move(pinned).error());
            ran = true;
        } else if (*pinned != nullptr) {
            (*pinned)->MultiGet(file_items, options);
            ran = true;
        }
    }
    if (!ran) {
        opened = table_cache.MultiGet((**file).number, (**file).file_size, file_items, options);
    }
    if (!opened.has_value()) {
        for (const std::size_t idx : file_indices) {
            requests[idx].result = std::unexpected(opened.error());
            decided[idx] = 1;
        }
        return;
    }
    for (std::size_t j = 0; j < file_indices.size(); ++j) {
        const std::size_t idx = file_indices[j];
        if (!file_items[j].result.has_value()) {
            requests[idx].result = std::unexpected(std::move(file_items[j].result).error());
            decided[idx] = 1;
        } else if (*file_items[j].result != TableLookupKind::Missing) {
            requests[idx].result = (*file_items[j].result == TableLookupKind::Value);
            decided[idx] = 1;
        }
    }
}

}  // namespace

Result<bool> LookupValue(const MemTable& mutable_memtable,
                         std::span<const MemTable* const> immutable_memtables,
                         const Version& version, TableCache& table_cache,
                         const InternalKeyComparator& comparator, const LookupKey& key,
                         std::vector<std::byte>& value, std::optional<SeekCharge>& seek,
                         const TableReadOptions& options, const PinnedTableCache* pinned_tables) {
    seek.reset();
    // Newest source with a visible entry decides. A tombstone decides absence,
    // unlike Missing, which permits searching older sources.
    if (const auto decision = SearchMemory(mutable_memtable, immutable_memtables, key, value);
        decision.has_value()) {
        return *decision;
    }

    PointLookup lookup{
        .table_cache = table_cache,
        .pinned_tables = pinned_tables,
        .key = key,
        .value = value,
        .seek = seek,
        .options = options,
        .previous = std::nullopt,
        .decided = false,
        .found_value = false,
    };
    const Status visited = ForEachOverlapping(
        version, comparator, key.user_key(), key.internal_key(),
        [&](const Candidate& candidate) -> Result<bool> { return lookup.Visit(candidate); });
    if (!visited.has_value()) {
        return std::unexpected(visited.error());
    }
    return lookup.result();
}

Result<bool> LookupValue(const MemTable& mutable_memtable, const MemTable* immutable_memtable,
                         const Version& version, TableCache& table_cache,
                         const InternalKeyComparator& comparator, const LookupKey& key,
                         std::vector<std::byte>& value, std::optional<SeekCharge>& seek,
                         const TableReadOptions& options, const PinnedTableCache* pinned_tables) {
    if (immutable_memtable != nullptr) {
        const MemTable* const one[1] = {immutable_memtable};
        return LookupValue(mutable_memtable, one, version, table_cache, comparator, key, value,
                           seek, options, pinned_tables);
    }
    return LookupValue(mutable_memtable, std::span<const MemTable* const>{}, version, table_cache,
                       comparator, key, value, seek, options, pinned_tables);
}

void LookupValues(const MemTable& mutable_memtable,
                  std::span<const MemTable* const> immutable_memtables, const Version& version,
                  TableCache& table_cache, const InternalKeyComparator& comparator,
                  std::span<BatchLookupRequest> requests, const TableReadOptions& options,
                  const std::atomic<bool>* stop, const PinnedTableCache* pinned_tables) {
    constexpr std::size_t InlineBatchCapacity = 32;
    std::array<std::size_t, InlineBatchCapacity> inline_active{};
    std::vector<std::size_t> overflow_active;
    std::span<std::size_t> active_storage;
    if (requests.size() <= InlineBatchCapacity) {
        active_storage = std::span(inline_active.data(), requests.size());
    } else {
        overflow_active.resize(requests.size());
        active_storage = overflow_active;
    }

    std::size_t active_size = 0;
    for (std::size_t idx = 0; idx < requests.size(); ++idx) {
        requests[idx].seek.reset();
        if (const auto decision = SearchMemory(mutable_memtable, immutable_memtables,
                                               *requests[idx].key, *requests[idx].value);
            decision.has_value()) {
            requests[idx].result = *decision;
        } else {
            requests[idx].result = false;
            active_storage[active_size++] = idx;
        }
    }
    if (active_size == 0 || Stopped(stop)) {
        return;
    }

    const Comparator& user_comparator = comparator.user_comparator();
    std::array<std::optional<Candidate>, InlineBatchCapacity> inline_previous{};
    std::array<std::uint8_t, InlineBatchCapacity> inline_decided{};
    std::array<std::size_t, InlineBatchCapacity> inline_file_indices{};
    std::array<TableMultiGetItem, InlineBatchCapacity> inline_file_items{};
    std::vector<std::optional<Candidate>> overflow_previous;
    std::vector<std::uint8_t> overflow_decided;
    std::vector<std::size_t> overflow_file_indices;
    std::vector<TableMultiGetItem> overflow_file_items;

    std::span<std::optional<Candidate>> previous;
    std::span<std::uint8_t> decided;
    std::span<std::size_t> file_indices_storage;
    std::span<TableMultiGetItem> file_items_storage;
    if (requests.size() <= InlineBatchCapacity) {
        previous = std::span(inline_previous.data(), requests.size());
        decided = std::span(inline_decided.data(), requests.size());
        file_indices_storage = std::span(inline_file_indices.data(), requests.size());
        file_items_storage = std::span(inline_file_items.data(), requests.size());
    } else {
        overflow_previous.resize(requests.size());
        overflow_decided.assign(requests.size(), 0);
        overflow_file_indices.resize(requests.size());
        overflow_file_items.resize(requests.size());
        previous = overflow_previous;
        decided = overflow_decided;
        file_indices_storage = overflow_file_indices;
        file_items_storage = overflow_file_items;
    }

    const auto compact_active = [&] {
        std::size_t write = 0;
        for (std::size_t read = 0; read < active_size; ++read) {
            const std::size_t idx = active_storage[read];
            if (decided[idx] == 0) {
                active_storage[write++] = idx;
            }
        }
        active_size = write;
    };

    if (const std::span<const Version::File> level0_files = version.files(0);
        !level0_files.empty()) {
        const ByteView min_key = requests[active_storage[0]].key->user_key();
        const ByteView max_key = requests[active_storage[active_size - 1]].key->user_key();
        LevelZeroList candidates;
        for (const Version::File& file : level0_files) {
            if (user_comparator.Compare(file->largest.user_key(), min_key) >= 0 &&
                user_comparator.Compare(file->smallest.user_key(), max_key) <= 0) {
                candidates.Push(&file);
            }
        }
        std::ranges::sort(candidates.span(), std::ranges::greater{},
                          [](const Version::File* file) { return (**file).number; });
        for (const Version::File* file : candidates.span()) {
            if (Stopped(stop)) {
                return;
            }
            std::size_t file_count = 0;
            for (std::size_t i = 0; i < active_size; ++i) {
                const std::size_t idx = active_storage[i];
                if (UserKeyInFileRange(**file, user_comparator, requests[idx].key->user_key())) {
                    file_indices_storage[file_count++] = idx;
                }
            }
            if (file_count == 0) {
                continue;
            }
            ApplyFileResults(file, 0, table_cache, pinned_tables, options, requests, previous,
                             file_indices_storage.first(file_count), file_items_storage, decided);
            compact_active();
            if (active_size == 0) {
                return;
            }
        }
    }

    for (std::uint32_t level = 1; level < NumLevels && active_size > 0; ++level) {
        const std::span<const Version::File> files = version.files(level);
        if (files.empty()) {
            continue;
        }
        auto file_it = files.begin();
        std::size_t pos = 0;
        while (pos < active_size && file_it != files.end()) {
            if (Stopped(stop)) {
                return;
            }
            const LookupKey& first_key = *requests[active_storage[pos]].key;
            file_it =
                std::ranges::partition_point(file_it, files.end(), [&](const Version::File& file) {
                    return comparator.Compare(file->largest.encoded(), first_key.internal_key()) <
                           0;
                });
            if (file_it == files.end()) {
                break;
            }
            if (user_comparator.Compare(first_key.user_key(), (*file_it)->smallest.user_key()) <
                0) {
                ++pos;
                continue;
            }
            std::size_t file_count = 0;
            file_indices_storage[file_count++] = active_storage[pos];
            ++pos;
            while (pos < active_size &&
                   comparator.Compare((*file_it)->largest.encoded(),
                                      requests[active_storage[pos]].key->internal_key()) >= 0) {
                file_indices_storage[file_count++] = active_storage[pos];
                ++pos;
            }
            ApplyFileResults(&*file_it, level, table_cache, pinned_tables, options, requests,
                             previous, file_indices_storage.first(file_count), file_items_storage,
                             decided);
            ++file_it;
        }
        compact_active();
    }
}

std::optional<SeekCharge> SampleCharge(const Version& version,
                                       const InternalKeyComparator& comparator,
                                       ByteView internal_key) {
    const Result<InternalKeyView> parsed = ParseInternalKey(internal_key);
    SampledOverlap sampled;
    static_cast<void>(
        ForEachOverlapping(version, comparator, parsed->user_key, internal_key,
                           [&](const Candidate& candidate) {  // GCOVR_EXCL_LINE: GCC lambda clone
                               return sampled.Visit(candidate);
                           }));
    return sampled.charge();
}

}  // namespace modern_leveldb

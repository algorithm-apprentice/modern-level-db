#ifndef MODERN_LEVELDB_ENGINE_SUPER_VERSION_H_
#define MODERN_LEVELDB_ENGINE_SUPER_VERSION_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "engine/table_cache.h"
#include "memory/memtable.h"
#include "metadata/version.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

// Bounded, wait-free write-once pin cache of TableCache::Handles owned by one
// SuperVersion. Enabled only when 0 < live_files <= table_cache_capacity / 2
// so at most half of the TableCache target capacity can be pinned per
// SuperVersion. Every TableCache from which handles are pinned must outlive
// this cache.
class PinnedTableCache final {
public:
    static constexpr std::size_t SlotCount = 128;
    static constexpr std::size_t SlotMask = SlotCount - 1;
    static_assert((SlotCount & SlotMask) == 0);

    PinnedTableCache() = default;
    PinnedTableCache(const PinnedTableCache&) = delete;
    PinnedTableCache& operator=(const PinnedTableCache&) = delete;
    PinnedTableCache(PinnedTableCache&&) = delete;
    PinnedTableCache& operator=(PinnedTableCache&&) = delete;
    ~PinnedTableCache() = default;

    // Configures eligibility before the owning SuperVersion is published.
    void Configure(std::size_t live_files, std::size_t table_cache_capacity) noexcept {
        enabled_ = live_files > 0 && live_files <= table_cache_capacity / 2;
    }

    [[nodiscard]] bool enabled() const noexcept { return enabled_; }

    // Wait-free steady-state lookup; on miss, claims an empty primary or
    // secondary slot to pin the table via `table_cache.Find()`.
    // Returns:
    // - non-null `const Table*`: pinned table valid for the SuperVersion lifetime
    // - `nullptr`: cache disabled, slot contended, invalid sentinel file number,
    //              or both probe slots occupied by other files (caller falls back)
    // - `Error`: `table_cache.Find()` failed (not cached; slot restored to Empty)
    [[nodiscard]] Result<const Table*> FindOrPin(TableCache& table_cache,
                                                 std::uint64_t file_number,
                                                 std::uint64_t file_size) const {
        if (!enabled_ || file_number == Empty || file_number == Claiming) {
            return nullptr;
        }
        const std::size_t primary = SlotIndex(file_number);
        const std::uint64_t state = entries_[primary].state.load(std::memory_order_acquire);
        if (state == file_number) {
            return entries_[primary].table;
        }
        return FindOrPinSlow(table_cache, file_number, file_size, primary, state);
    }

    [[nodiscard]] static constexpr std::size_t SlotIndex(std::uint64_t file_number) noexcept {
        return static_cast<std::size_t>((file_number * 0x9e3779b97f4a7c15ULL) >> 57U);
    }

private:
    static constexpr std::uint64_t Empty = 0;
    static constexpr std::uint64_t Claiming = std::numeric_limits<std::uint64_t>::max();

    struct Entry {
        std::atomic<std::uint64_t> state{Empty};
        const Table* table = nullptr;
    };

    [[nodiscard]] Result<const Table*> FindOrPinSlow(TableCache& table_cache,
                                                     std::uint64_t file_number,
                                                     std::uint64_t file_size, std::size_t primary,
                                                     std::uint64_t observed) const;
    [[nodiscard]] Result<const Table*> ClaimAndPin(TableCache& table_cache, std::size_t slot,
                                                   std::uint64_t file_number,
                                                   std::uint64_t file_size) const;

    bool enabled_ = false;
    mutable std::array<Entry, SlotCount> entries_{};
    mutable std::array<std::optional<TableCache::Handle>, SlotCount> handles_{};
};

// Immutable read snapshot of the active mutable memtable, queued immutable
// memtables (newest-to-oldest), and current Version. Shared across readers via
// intrusive refcounting and per-thread TLS slots so steady-state point reads
// avoid global mutex acquisitions and shared refcount cache-line contention.
struct SuperVersion final {
    static constexpr std::size_t InlineImmutableCapacity = 4;

    std::shared_ptr<const MemTable> mutable_memtable;
    std::array<std::shared_ptr<const MemTable>, InlineImmutableCapacity> inline_immutables{};
    std::array<const MemTable*, InlineImmutableCapacity> inline_immutable_ptrs{};
    std::size_t inline_immutable_count = 0;
    std::vector<std::shared_ptr<const MemTable>> overflow_immutables;
    std::vector<const MemTable*> overflow_immutable_ptrs;
    std::shared_ptr<const Version> version;
    // Declared after `version` so pinned TableCache::Handles release before
    // dropping the Version reference (preserving LiveFiles() liveness).
    PinnedTableCache pinned_tables;
    std::uint64_t version_number = 0;

    std::atomic<std::uint32_t> refs{1};

    void Ref() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] bool Unref() noexcept {
        return refs.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }

    [[nodiscard]] std::span<const MemTable* const> immutable_ptrs() const noexcept {
        if (!overflow_immutable_ptrs.empty()) {
            return overflow_immutable_ptrs;
        }
        return {inline_immutable_ptrs.data(), inline_immutable_count};
    }

    [[nodiscard]] std::span<const std::shared_ptr<const MemTable>> immutable_owners()
        const noexcept {
        if (!overflow_immutables.empty()) {
            return overflow_immutables;
        }
        return {inline_immutables.data(), inline_immutable_count};
    }

    // Pre-reserve overflow buffers before an allocation-sensitive commit point.
    void ReserveImmutables(std::size_t max_immutables) {
        if (max_immutables > InlineImmutableCapacity) {
            overflow_immutables.reserve(max_immutables);
            overflow_immutable_ptrs.reserve(max_immutables);
        }
    }
};

void UnrefSuperVersion(SuperVersion* sv) noexcept;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct alignas(64) SuperVersionSlot final {
    // nullptr: empty; SuperVersionInUseSentinel(): checked out by owning thread;
    // otherwise: cached idle SuperVersion* holding 1 intrusive ref.
    std::atomic<void*> ptr{nullptr};
    std::atomic<bool> detached{false};
    std::atomic<bool> db_destroyed{false};
    // Serializes ~ThreadSlotRegistry() slot teardown with SuperVersionCache::Shutdown()
    // so SuperVersion::pinned_tables never outlive DatabaseEngine::table_cache_.
    std::mutex teardown_mutex;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// Sentinel stored in SuperVersionSlot::ptr while the owning thread is actively
// executing a read using the slot's SuperVersion.
inline void* SuperVersionInUseSentinel() noexcept {
    static std::byte sentinel{};
    return &sentinel;
}

// Per-database thread-local SuperVersion cache and deterministic reclamation
// manager. Install(), AcquireCurrentLocked(), and Shutdown() require the
// engine's mutex_ to be held by the caller.
class SuperVersionCache final {
public:
    SuperVersionCache();
    SuperVersionCache(const SuperVersionCache&) = delete;
    SuperVersionCache& operator=(const SuperVersionCache&) = delete;
    SuperVersionCache(SuperVersionCache&&) = delete;
    SuperVersionCache& operator=(SuperVersionCache&&) = delete;
    ~SuperVersionCache();

    [[nodiscard]] std::uint64_t current_version_number() const noexcept {
        return version_number_.load(std::memory_order_acquire);
    }

    // Publishes `next` as the active SuperVersion, bumps version_number_, sweeps
    // idle thread-local slots, and unrefs the previous current SuperVersion.
    // Performs zero heap allocations.
    void Install(std::unique_ptr<SuperVersion> next) noexcept;

    // Sweeps all idle TLS slots without destroying current_.
    void SweepIdle() noexcept;

    // Marks the cache shutting down, sweeps all idle TLS slots, marks every slot
    // destroyed, and drops current_. Must run only after active reads finish.
    void Shutdown() noexcept;

    struct Lease {
        SuperVersion* sv = nullptr;
        SuperVersionSlot* slot = nullptr;
        bool from_tls = false;
    };

    // Fast path: checks out the current thread's cached SuperVersion with zero
    // mutex acquisitions. On miss or stale version, locks `engine_mutex` to
    // acquire the current SuperVersion.
    [[nodiscard]] Lease Acquire(std::mutex& engine_mutex);

    // Caller holds engine mutex_; returns a Ref()'d current SuperVersion.
    [[nodiscard]] SuperVersion* AcquireCurrentLocked() noexcept;

    // Returns the SuperVersion to the thread's TLS slot if still current, or
    // unrefs it immediately if stale or shutting down.
    void Release(const Lease& lease) noexcept;

private:
    void SweepIdleInternal(bool mark_destroyed) noexcept;
    [[nodiscard]] SuperVersionSlot* GetOrRegisterThreadSlot() noexcept;

    std::uint64_t db_id_;
    std::atomic<std::uint64_t> version_number_{0};
    SuperVersion* current_ = nullptr;

    std::mutex slots_mutex_;
    std::vector<std::shared_ptr<SuperVersionSlot>> slots_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_SUPER_VERSION_H_

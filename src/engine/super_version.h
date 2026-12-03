#ifndef MODERN_LEVELDB_ENGINE_SUPER_VERSION_H_
#define MODERN_LEVELDB_ENGINE_SUPER_VERSION_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "memory/memtable.h"
#include "metadata/version.h"

namespace modern_leveldb {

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

    // Pre-reserve overflow buffers before an allocation-sensitive commit point.
    void ReserveImmutables(std::size_t max_immutables) {
        if (max_immutables > InlineImmutableCapacity) {
            overflow_immutables.reserve(max_immutables);
            overflow_immutable_ptrs.reserve(max_immutables);
        }
    }
};

inline void UnrefSuperVersion(SuperVersion* sv) noexcept {
    if (sv != nullptr && sv->Unref()) {
        delete sv;  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 nonnull delete receiver
    }
}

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
    // mutex acquisitions. On miss or stale version, calls `acquire_current()`.
    template <typename AcquireSlowFn>
    [[nodiscard]] Lease Acquire(AcquireSlowFn&& acquire_current) {
        SuperVersionSlot* const slot = GetOrRegisterThreadSlot();
        if (slot == nullptr) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 OOM TLS fallback
            return Lease{.sv = acquire_current(), .slot = nullptr, .from_tls = false};  // GCOVR_EXCL_LINE: OOM TLS fallback
        }
        void* const in_use = SuperVersionInUseSentinel();
        void* const prev = slot->ptr.exchange(in_use, std::memory_order_acq_rel);
        if (prev == in_use) {
            // Re-entrant read on the same thread; leave slot untouched on release.
            return Lease{.sv = acquire_current(), .slot = nullptr, .from_tls = false};
        }
        if (prev != nullptr) {
            auto* const cached = static_cast<SuperVersion*>(prev);
            if (cached->version_number == version_number_.load(std::memory_order_acquire)) {
                return Lease{.sv = cached, .slot = slot, .from_tls = true};
            }
            UnrefSuperVersion(cached);
        }
        SuperVersion* const fresh = acquire_current();
        return Lease{.sv = fresh, .slot = slot, .from_tls = true};
    }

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

#include "engine/super_version.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace modern_leveldb {
namespace {

std::atomic<std::uint64_t> g_next_super_version_db_id{1};

struct ThreadSlotEntry {
    std::uint64_t db_id = 0;
    std::shared_ptr<SuperVersionSlot> slot;
};

class ThreadSlotRegistry final {
public:
    ~ThreadSlotRegistry() {
        for (const ThreadSlotEntry& entry : entries_) {
            void* const prev = entry.slot->ptr.exchange(nullptr, std::memory_order_acq_rel);
            if (prev != nullptr) {
                UnrefSuperVersion(static_cast<SuperVersion*>(prev));
            }
            entry.slot->detached.store(true, std::memory_order_release);
        }
    }

    [[nodiscard]] SuperVersionSlot* Find(std::uint64_t db_id) noexcept {
        if (last_db_id_ == db_id) {
            return last_slot_;
        }
        for (const ThreadSlotEntry& entry : entries_) {
            if (entry.db_id == db_id) {
                last_db_id_ = db_id;
                last_slot_ = entry.slot.get();
                return last_slot_;
            }
        }
        return nullptr;
    }

    void PruneDestroyed() noexcept {
        std::erase_if(entries_, [&](const ThreadSlotEntry& entry) {
            if (!entry.slot->db_destroyed.load(std::memory_order_acquire)) {
                return false;
            }
            if (last_db_id_ == entry.db_id) {
                last_db_id_ = 0;
                last_slot_ = nullptr;
            }
            return true;
        });
    }

    [[nodiscard]] SuperVersionSlot* Add(std::uint64_t db_id,
                                        std::shared_ptr<SuperVersionSlot> slot) {
        SuperVersionSlot* const raw = slot.get();
        entries_.push_back(ThreadSlotEntry{.db_id = db_id, .slot = std::move(slot)});
        last_db_id_ = db_id;
        last_slot_ = raw;
        return raw;
    }

private:
    std::uint64_t last_db_id_ = 0;
    SuperVersionSlot* last_slot_ = nullptr;
    std::vector<ThreadSlotEntry> entries_;
};

ThreadSlotRegistry& CurrentThreadSlots() {
    thread_local ThreadSlotRegistry registry;
    return registry;
}

}  // namespace

void UnrefSuperVersion(SuperVersion* sv) noexcept {
    if (sv != nullptr && sv->Unref()) {
        delete sv;  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 nonnull delete receiver
    }
}

// GCOVR_EXCL_START: GCC emits duplicate constructor/destructor ABI clones
SuperVersionCache::SuperVersionCache()
    : db_id_(g_next_super_version_db_id.fetch_add(1, std::memory_order_relaxed)) {}

SuperVersionCache::~SuperVersionCache() { Shutdown(); }
// GCOVR_EXCL_STOP

void SuperVersionCache::Install(std::unique_ptr<SuperVersion> next) noexcept {
    const std::uint64_t next_number =
        current_ == nullptr ? 1 : current_->version_number + 1;
    next->version_number = next_number;
    SuperVersion* const previous = std::exchange(current_, next.release());
    version_number_.store(next_number, std::memory_order_seq_cst);
    SweepIdleInternal(/*mark_destroyed=*/false);
    UnrefSuperVersion(previous);
}

void SuperVersionCache::SweepIdle() noexcept { SweepIdleInternal(/*mark_destroyed=*/false); }

void SuperVersionCache::Shutdown() noexcept {
    SweepIdleInternal(/*mark_destroyed=*/true);
    SuperVersion* const previous = std::exchange(current_, nullptr);
    UnrefSuperVersion(previous);
}

SuperVersion* SuperVersionCache::AcquireCurrentLocked() noexcept {
    current_->Ref();
    return current_;
}

SuperVersionCache::Lease SuperVersionCache::Acquire(std::mutex& engine_mutex) {
    auto acquire_current = [&] {
        const std::lock_guard lock(engine_mutex);
        return AcquireCurrentLocked();
    };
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

void SuperVersionCache::Release(const Lease& lease) noexcept {
    if (!lease.from_tls) {
        UnrefSuperVersion(lease.sv);
        return;
    }
    const std::uint64_t lease_version = lease.sv->version_number;
    if (lease_version != version_number_.load(std::memory_order_acquire)) {
        lease.slot->ptr.store(nullptr, std::memory_order_release);
        UnrefSuperVersion(lease.sv);
        return;
    }
    // Dekker pair with Install(): seq_cst store of cached pointer followed by
    // seq_cst re-check using the pre-captured lease_version so we never
    // dereference lease.sv after publishing it to the slot.
    lease.slot->ptr.store(lease.sv, std::memory_order_seq_cst);
    if (lease_version != version_number_.load(std::memory_order_seq_cst)) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 narrow concurrent Install race
        // GCOVR_EXCL_START: narrow preemption window between slot store and version check
        void* expected = lease.sv;
        if (lease.slot->ptr.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
            UnrefSuperVersion(lease.sv);
        }
        // GCOVR_EXCL_STOP
    }
}

void SuperVersionCache::SweepIdleInternal(bool mark_destroyed) noexcept {
    void* const in_use = SuperVersionInUseSentinel();
    const std::lock_guard lock(slots_mutex_);
    std::size_t write_index = 0;
    for (std::size_t read_index = 0; read_index < slots_.size(); ++read_index) {
        std::shared_ptr<SuperVersionSlot>& slot = slots_[read_index];
        void* expected = slot->ptr.load(std::memory_order_seq_cst);
        while (expected != nullptr && expected != in_use) {
            if (slot->ptr.compare_exchange_weak(expected, nullptr, std::memory_order_acq_rel,  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 atomic CAS contention retry
                                                std::memory_order_acquire)) {
                UnrefSuperVersion(static_cast<SuperVersion*>(expected));
                break;
            }
        }
        if (mark_destroyed) {
            slot->db_destroyed.store(true, std::memory_order_release);
            continue;
        }
        if (!slot->detached.load(std::memory_order_acquire)) {
            if (write_index != read_index) {
                slots_[write_index] = std::move(slot);
            }
            ++write_index;
        }
    }
    slots_.resize(write_index);
}

SuperVersionSlot* SuperVersionCache::GetOrRegisterThreadSlot() noexcept {
    try {
        ThreadSlotRegistry& registry = CurrentThreadSlots();
        if (SuperVersionSlot* const existing = registry.Find(db_id_); existing != nullptr) {
            return existing;
        }
        registry.PruneDestroyed();
        auto slot = std::make_shared<SuperVersionSlot>();
        SuperVersionSlot* const raw = slot.get();
        {
            const std::lock_guard lock(slots_mutex_);
            slots_.push_back(slot);
        }
        try {
            return registry.Add(db_id_, std::move(slot));
        } catch (...) {  // GCOVR_EXCL_START: OOM fallback after slot registration
            raw->detached.store(true, std::memory_order_release);
            return nullptr;
        }  // GCOVR_EXCL_STOP
    } catch (...) {  // GCOVR_EXCL_START: OOM fallback to non-TLS reads
        return nullptr;
    }  // GCOVR_EXCL_STOP
}

}  // namespace modern_leveldb

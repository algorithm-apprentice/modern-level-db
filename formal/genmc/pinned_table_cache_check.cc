// GenMC weak-memory model checking harness for SuperVersion::PinnedTableCache
// (`src/engine/super_version.h`, `src/engine/super_version.cc:83-138`).
//
// Proves under RC11 and IMM:
// 1. Concurrent cold-miss racing on the same file_number is wait-free and
//    race-free: all readers observing a published slot read the exact intact
//    Table payload.
// 2. Open failure rollback (ClaimRollback: Claiming -> Empty) cleanly unblocks
//    concurrent and subsequent claimers with zero stuck Claiming slots and zero
//    data races.
// 3. 2-probe linear probing under triple hash collisions guarantees every
//    file_number occupies AT MOST ONE slot (no duplicate pins) and graceful
//    nullptr fallback when both primary and secondary slots are occupied.

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <pthread.h>

namespace {

struct FakeTable {
    std::uint64_t file_number = 0;
    int magic = 0;
};

struct PinnedTableCacheModel {
    static constexpr std::size_t SlotCount = 4;
    static constexpr std::size_t SlotMask = SlotCount - 1;
    static constexpr std::uint64_t Empty = 0;
    static constexpr std::uint64_t Claiming = std::numeric_limits<std::uint64_t>::max();

    struct Entry {
        std::atomic<std::uint64_t> state{Empty};
        const FakeTable* table = nullptr;
    };

    mutable std::array<Entry, SlotCount> entries_{};

    static constexpr std::size_t SlotIndex(std::uint64_t file_number) noexcept {
        return static_cast<std::size_t>(file_number & SlotMask);
    }

    const FakeTable* ClaimAndPin(std::size_t slot, std::uint64_t file_number,
                                 const FakeTable* opened_table, bool fail_open) const {
        std::uint64_t expected = Empty;
        if (!entries_[slot].state.compare_exchange_strong(
                expected, Claiming, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (expected == file_number) {
                return entries_[slot].table;
            }
            return nullptr;
        }
        if (fail_open) {
            // Exact ClaimRollback destructor action on Find() error/exception.
            entries_[slot].state.store(Empty, std::memory_order_release);
            return nullptr;
        }
        entries_[slot].table = opened_table;
#ifdef GENMC_INJECT_BUG
        // Deliberate bug for negative self-test: relaxed publication races on entries_[slot].table.
        entries_[slot].state.store(file_number, std::memory_order_relaxed);
#else
        entries_[slot].state.store(file_number, std::memory_order_release);
#endif
        return opened_table;
    }

    const FakeTable* FindOrPin(std::uint64_t file_number, const FakeTable* opened_table,
                               bool fail_open = false) const {
        const std::size_t primary = SlotIndex(file_number);
        const std::uint64_t observed = entries_[primary].state.load(std::memory_order_acquire);
        if (observed == file_number) {
            return entries_[primary].table;
        }
        if (observed == Empty) {
            return ClaimAndPin(primary, file_number, opened_table, fail_open);
        }
        if (observed == Claiming) {
            return nullptr;
        }
        const std::size_t secondary = (primary + 1) & SlotMask;
        const std::uint64_t secondary_state =
            entries_[secondary].state.load(std::memory_order_acquire);
        if (secondary_state == file_number) {
            return entries_[secondary].table;
        }
        if (secondary_state == Empty) {
            return ClaimAndPin(secondary, file_number, opened_table, fail_open);
        }
        return nullptr;
    }
};

// --- Scenario 1: Same-file concurrent cold race + steady-state hit ---
PinnedTableCacheModel g_same_cache;
FakeTable g_table_1{1, 111};

void* SameFileWorker(void*) {
    const FakeTable* t = g_same_cache.FindOrPin(1, &g_table_1, /*fail_open=*/false);
    if (t != nullptr) {
        assert(t->file_number == 1);
        assert(t->magic == 111);
    }
    return nullptr;
}

// --- Scenario 2: Open-error rollback racing with concurrent claimer ---
PinnedTableCacheModel g_rollback_cache;

void* FailingClaimer(void*) {
    const FakeTable* t = g_rollback_cache.FindOrPin(1, &g_table_1, /*fail_open=*/true);
    if (t != nullptr) {
        // Only possible if SucceedingClaimer already published file 1 first.
        assert(t->file_number == 1);
        assert(t->magic == 111);
    }
    return nullptr;
}

void* SucceedingClaimer(void*) {
    const FakeTable* t = g_rollback_cache.FindOrPin(1, &g_table_1, /*fail_open=*/false);
    if (t != nullptr) {
        assert(t->file_number == 1);
        assert(t->magic == 111);
    }
    return nullptr;
}

// --- Scenario 3: 3 colliding files (all SlotIndex == 1) racing concurrently ---
PinnedTableCacheModel g_collide_cache;
FakeTable g_col_a{1, 101};
FakeTable g_col_b{5, 505};
FakeTable g_col_c{9, 909};

void* CollideWorkerA(void*) {
    const FakeTable* t = g_collide_cache.FindOrPin(1, &g_col_a);
    if (t != nullptr) {
        assert(t->file_number == 1 && t->magic == 101);
    }
    return nullptr;
}

void* CollideWorkerB(void*) {
    const FakeTable* t = g_collide_cache.FindOrPin(5, &g_col_b);
    if (t != nullptr) {
        assert(t->file_number == 5 && t->magic == 505);
    }
    return nullptr;
}

void* CollideWorkerC(void*) {
    const FakeTable* t = g_collide_cache.FindOrPin(9, &g_col_c);
    if (t != nullptr) {
        assert(t->file_number == 9 && t->magic == 909);
    }
    return nullptr;
}

}  // namespace

int main() {
#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 1
    // 1. Same-file concurrent cold race.
    {
        pthread_t t1, t2, t3;
        pthread_create(&t1, nullptr, SameFileWorker, nullptr);
        pthread_create(&t2, nullptr, SameFileWorker, nullptr);
        pthread_create(&t3, nullptr, SameFileWorker, nullptr);
        pthread_join(t1, nullptr);
        pthread_join(t2, nullptr);
        pthread_join(t3, nullptr);

        // Slot 1 must be published with file 1; steady-state lookup must hit.
        const FakeTable* hit = g_same_cache.FindOrPin(1, &g_table_1);
        assert(hit == &g_table_1);
        assert(g_same_cache.entries_[1].state.load(std::memory_order_acquire) == 1);
        assert(g_same_cache.entries_[2].state.load(std::memory_order_acquire) ==
               PinnedTableCacheModel::Empty);
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 2
    // 2. Open-error rollback leaves slot recoverable (never stuck in Claiming).
    {
        pthread_t t1, t2;
        pthread_create(&t1, nullptr, FailingClaimer, nullptr);
        pthread_create(&t2, nullptr, SucceedingClaimer, nullptr);
        pthread_join(t1, nullptr);
        pthread_join(t2, nullptr);

        const std::uint64_t state =
            g_rollback_cache.entries_[1].state.load(std::memory_order_acquire);
        assert(state == PinnedTableCacheModel::Empty || state == 1);
        // Immediate retry after threads finish must always succeed and pin file 1.
        const FakeTable* final_hit = g_rollback_cache.FindOrPin(1, &g_table_1);
        assert(final_hit == &g_table_1);
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 3
    // 3. Triple hash collision: at most one slot per file number, never stuck Claiming.
    {
        pthread_t ta, tb, tc;
        pthread_create(&ta, nullptr, CollideWorkerA, nullptr);
        pthread_create(&tb, nullptr, CollideWorkerB, nullptr);
        pthread_create(&tc, nullptr, CollideWorkerC, nullptr);
        pthread_join(ta, nullptr);
        pthread_join(tb, nullptr);
        pthread_join(tc, nullptr);

        const std::uint64_t s1 = g_collide_cache.entries_[1].state.load(std::memory_order_acquire);
        const std::uint64_t s2 = g_collide_cache.entries_[2].state.load(std::memory_order_acquire);
        assert(s1 != PinnedTableCacheModel::Empty);
        assert(s1 != PinnedTableCacheModel::Claiming);
        assert(s2 != PinnedTableCacheModel::Claiming);
        // Primary and secondary slots must NEVER hold the same file_number!
        assert(s1 != s2);
    }
#endif

    return 0;
}

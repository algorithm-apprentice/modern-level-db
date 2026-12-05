// GenMC weak-memory model checking harness for ClockBlockCache's lock-free
// slot pin / erase / victim-claim / release protocol
// (`src/table/clock_block_cache_protocol.h`, `src/table/clock_block_cache.cc`).
//
// Proves under RC11:
// 1. Zero data races on slot key/hash/value/owner fields across concurrent
//    Lookup (TryPin + MatchesPinned + payload read + DropPin + FinishRelease),
//    Erase (CAS Live -> Erased + immediate or deferred reclaim), and
//    ReserveVictim (ClaimObservedPosition + slot reuse with a new key/payload).
// 2. Every pinned hit observes the exact intact payload matching its key
//    (never torn, never overwritten by concurrent eviction/reuse).
// 3. Every retired entry is reclaimed strictly once (no double-free, no UAF,
//    no leak once all threads complete).

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <pthread.h>
#include <span>

namespace {

// Exact constants and protocol functions from src/table/clock_block_cache_protocol.h.
inline constexpr std::uint64_t StateMask = 3;
inline constexpr std::uint64_t Empty = 0;
inline constexpr std::uint64_t Writing = 1;
inline constexpr std::uint64_t Live = 2;
inline constexpr std::uint64_t Erased = 3;
inline constexpr std::uint64_t Visited = 4;
inline constexpr std::uint64_t OnePin = 8;

struct Key {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
};

struct Entry {
    int payload;
    int alive;
    int freed_count;
};

struct Slot {
    const Entry* value = nullptr;
    Entry* owner = nullptr;
    std::atomic<std::uint64_t> metadata{Empty};
    std::uint64_t key_lo = 0;
    std::uint64_t key_hi = 0;
    std::uint32_t hash = 0;
};

struct PinObservation {
    std::uint64_t word;
    std::size_t remaining;
};

enum class PositionClaim { Skipped, LiveClaim, ErasedClaim };

bool PinOnce(Slot& slot, std::uint64_t& observed) noexcept {
    const auto pinned = (observed + OnePin) | Visited;
    return slot.metadata.compare_exchange_strong(observed, pinned, std::memory_order_acquire,
                                                 std::memory_order_relaxed);
}

bool PinFromObservation(Slot& slot, PinObservation observation) noexcept {
    for (std::size_t attempt = 0; attempt < observation.remaining; ++attempt) {
        if ((observation.word & StateMask) != Live) {
            return false;
        }
        if (PinOnce(slot, observation.word)) {
            return true;
        }
    }
    return false;
}

PositionClaim ClaimObservedPosition(Slot& slot, std::uint64_t observed) noexcept {
    if ((observed & StateMask) == Erased && observed / OnePin == 0) {
        slot.metadata.exchange(Writing, std::memory_order_acq_rel);
        return PositionClaim::ErasedClaim;
    }
    if (observed / OnePin != 0 || (observed & StateMask) != Live) {
        return PositionClaim::Skipped;
    }
    if ((observed & Visited) != 0) {
        static_cast<void>(slot.metadata.compare_exchange_strong(
            observed, observed & ~Visited, std::memory_order_acq_rel, std::memory_order_acquire));
        return PositionClaim::Skipped;
    }
    if (slot.metadata.compare_exchange_strong(observed, Writing, std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
        return PositionClaim::LiveClaim;
    }
    return PositionClaim::Skipped;
}

bool MatchesPinned(const Slot& slot, std::uint32_t hash, Key key) noexcept {
    return slot.hash == hash && slot.key_lo == key.lo && slot.key_hi == key.hi;
}

constexpr std::uint32_t kHashA = 0x11111111U;
constexpr std::uint32_t kHashB = 0x22222222U;
constexpr int kPayloadA = 101;
constexpr int kPayloadB = 202;

Key MakeKey(std::uint8_t tag) { return Key{.lo = tag, .hi = 0}; }

pthread_mutex_t g_shard_mutex = PTHREAD_MUTEX_INITIALIZER;
Entry g_entry_a{kPayloadA, 1, 0};
Entry g_entry_b{kPayloadB, 1, 0};
Slot g_slot{};

void ReclaimEntry(Entry* entry) {
    assert(entry != nullptr);
    assert(entry->alive == 1);
    entry->alive = 0;
    entry->freed_count += 1;
}

void PublishEntry(Slot& slot, Key key, std::uint32_t hash, Entry* entry) {
    slot.key_lo = key.lo;
    slot.key_hi = key.hi;
    slot.hash = hash;
    slot.owner = entry;
    slot.value = entry;
#ifdef GENMC_INJECT_BUG
    // Deliberate bug for negative self-test: relaxed publish allows reader to
    // acquire pin and observe uninitialized/stale key/owner under weak memory.
    slot.metadata.store(Live | Visited | OnePin, std::memory_order_relaxed);
#else
    slot.metadata.store(Live | Visited | OnePin, std::memory_order_release);
#endif
}

// Mirrors clock_cache_detail::DropPin + FinishRelease (`src/table/clock_block_cache.cc:429-459`).
void DropAndFinishPin(Slot& slot) {
    const auto previous = slot.metadata.fetch_sub(OnePin, std::memory_order_release);
    if ((previous & StateMask) == Erased && previous / OnePin == 1) {
        pthread_mutex_lock(&g_shard_mutex);
        const auto observed = slot.metadata.load(std::memory_order_acquire);
        if ((observed & StateMask) == Erased && observed / OnePin == 0) {
            slot.metadata.exchange(Writing, std::memory_order_acq_rel);
            Entry* retired = slot.owner;
            slot.owner = nullptr;
            slot.value = nullptr;
            slot.metadata.store(Empty, std::memory_order_release);
            pthread_mutex_unlock(&g_shard_mutex);
            ReclaimEntry(retired);
            return;
        }
        pthread_mutex_unlock(&g_shard_mutex);
    }
}

void* ReaderThread(void*) {
    const Key key_a = MakeKey(1);
    const Key key_b = MakeKey(2);
    const std::uint64_t initial = g_slot.metadata.load(std::memory_order_acquire);
    if (PinFromObservation(g_slot, {initial, /*remaining=*/2})) {
        if (MatchesPinned(g_slot, kHashA, key_a)) {
            assert(g_slot.owner->alive == 1);
            assert(g_slot.owner->payload == kPayloadA);
        } else if (MatchesPinned(g_slot, kHashB, key_b)) {
            assert(g_slot.owner->alive == 1);
            assert(g_slot.owner->payload == kPayloadB);
        } else {
            assert(false && "pinned live slot had unknown key");
        }
        DropAndFinishPin(g_slot);
    }
    return nullptr;
}

void* EvictorReinserterThread(void*) {
    // 1. Erase key A (exact Shard::Erase logic from src/table/clock_block_cache.cc:371-384).
    Entry* retired_a = nullptr;
    pthread_mutex_lock(&g_shard_mutex);
    auto prev = g_slot.metadata.load(std::memory_order_acquire);
    if ((prev & StateMask) == Live) {
        while (!g_slot.metadata.compare_exchange_weak(
            prev, (prev & ~StateMask) | Erased, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        }
        if (prev / OnePin == 0) {
            g_slot.metadata.exchange(Writing, std::memory_order_acq_rel);
            retired_a = g_slot.owner;
            g_slot.owner = nullptr;
            g_slot.value = nullptr;
            g_slot.metadata.store(Empty, std::memory_order_release);
        }
    }
    pthread_mutex_unlock(&g_shard_mutex);
    if (retired_a != nullptr) {
        ReclaimEntry(retired_a);
    }

    // 2. Attempt victim claim (exact ClaimObservedPosition) and reuse slot for key B.
    Entry* retired_erased = nullptr;
    bool inserted_b = false;
    pthread_mutex_lock(&g_shard_mutex);
    const auto observed = g_slot.metadata.load(std::memory_order_acquire);
    bool have_writing = false;
    if ((observed & StateMask) == Empty) {
        g_slot.metadata.exchange(Writing, std::memory_order_acq_rel);
        have_writing = true;
    } else {
        const PositionClaim claim = ClaimObservedPosition(g_slot, observed);
        if (claim == PositionClaim::ErasedClaim) {
            retired_erased = g_slot.owner;
            g_slot.owner = nullptr;
            g_slot.value = nullptr;
            have_writing = true;
        }
    }
    if (have_writing) {
        PublishEntry(g_slot, MakeKey(2), kHashB, &g_entry_b);
        inserted_b = true;
    }
    pthread_mutex_unlock(&g_shard_mutex);

    if (retired_erased != nullptr) {
        ReclaimEntry(retired_erased);
    }
    if (inserted_b) {
        DropAndFinishPin(g_slot);
    }
    return nullptr;
}

// --- Scenario 2: CLOCK second-chance LiveClaim eviction + slot reuse vs concurrent reader ---
Slot g_clock_slot{};
Entry g_clock_a{kPayloadA, 1, 0};
Entry g_clock_b{kPayloadB, 1, 0};

void* ClockReaderThread(void*) {
    const Key key_a = MakeKey(1);
    const Key key_b = MakeKey(2);
    const std::uint64_t initial = g_clock_slot.metadata.load(std::memory_order_acquire);
    if (PinFromObservation(g_clock_slot, {initial, /*remaining=*/2})) {
        if (MatchesPinned(g_clock_slot, kHashA, key_a)) {
            assert(g_clock_slot.owner->alive == 1);
            assert(g_clock_slot.owner->payload == kPayloadA);
        } else if (MatchesPinned(g_clock_slot, kHashB, key_b)) {
            assert(g_clock_slot.owner->alive == 1);
            assert(g_clock_slot.owner->payload == kPayloadB);
        } else {
            assert(false && "pinned clock slot had unknown key");
        }
        DropAndFinishPin(g_clock_slot);
    }
    return nullptr;
}

void* ClockHandThread(void*) {
    // Two clock-hand passes: pass 1 clears Visited bit (Live|Visited -> Live),
    // pass 2 attempts LiveClaim (Live with 0 pins -> Writing) and reuses slot for B.
    Entry* retired_a = nullptr;
    bool inserted_b = false;
    pthread_mutex_lock(&g_shard_mutex);
    for (int pass = 0; pass < 2; ++pass) {
        const auto observed = g_clock_slot.metadata.load(std::memory_order_acquire);
        const PositionClaim claim = ClaimObservedPosition(g_clock_slot, observed);
        if (claim == PositionClaim::LiveClaim) {
            retired_a = g_clock_slot.owner;
            g_clock_slot.owner = nullptr;
            g_clock_slot.value = nullptr;
            PublishEntry(g_clock_slot, MakeKey(2), kHashB, &g_clock_b);
            inserted_b = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_shard_mutex);
    if (retired_a != nullptr) {
        ReclaimEntry(retired_a);
    }
    if (inserted_b) {
        DropAndFinishPin(g_clock_slot);
    }
    return nullptr;
}

}  // namespace

int main() {
#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 1
    // Scenario 1: Erase + ErasedClaim + slot reuse vs 2 concurrent readers.
    {
        const Key key_a = MakeKey(1);
        g_slot.key_lo = key_a.lo;
        g_slot.key_hi = key_a.hi;
        g_slot.hash = kHashA;
        g_slot.owner = &g_entry_a;
        g_slot.value = &g_entry_a;
        g_slot.metadata.store(Live | Visited, std::memory_order_release);

        pthread_t r1, r2, w;
        pthread_create(&r1, nullptr, ReaderThread, nullptr);
        pthread_create(&r2, nullptr, ReaderThread, nullptr);
        pthread_create(&w, nullptr, EvictorReinserterThread, nullptr);

        pthread_join(r1, nullptr);
        pthread_join(r2, nullptr);
        pthread_join(w, nullptr);

        assert(g_entry_a.freed_count == 1);
        assert(g_entry_a.alive == 0);
        assert(g_entry_b.freed_count == 0);
        assert(g_entry_b.alive == 1);
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 2
    // Scenario 2: CLOCK second-chance Visited-clear + LiveClaim + reuse vs 2 concurrent readers.
    {
        const Key key_a = MakeKey(1);
        g_clock_slot.key_lo = key_a.lo;
        g_clock_slot.key_hi = key_a.hi;
        g_clock_slot.hash = kHashA;
        g_clock_slot.owner = &g_clock_a;
        g_clock_slot.value = &g_clock_a;
        g_clock_slot.metadata.store(Live | Visited, std::memory_order_release);

        pthread_t r1, r2, hand;
        pthread_create(&r1, nullptr, ClockReaderThread, nullptr);
        pthread_create(&r2, nullptr, ClockReaderThread, nullptr);
        pthread_create(&hand, nullptr, ClockHandThread, nullptr);
        pthread_join(r1, nullptr);
        pthread_join(r2, nullptr);
        pthread_join(hand, nullptr);

        // Either A was evicted & replaced by B (A freed once, B alive), or readers
        // pinned/re-visited A during the hand scan so A stayed Live & unfreed.
        assert((g_clock_a.freed_count == 1 && g_clock_a.alive == 0 && g_clock_b.alive == 1) ||
               (g_clock_a.freed_count == 0 && g_clock_a.alive == 1 && g_clock_b.alive == 1));
    }
#endif
    return 0;
}

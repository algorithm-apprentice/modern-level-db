// GenMC weak-memory model checking harness for TableCache::ReuseShard
// (`src/engine/table_cache.h`, `src/engine/table_cache.cc:18-66`).
//
// Proves under RC11 and IMM:
// 1. Capacity saturation: once `opens` exceeds `capacity`, concurrent
//    RecordOpen / RecordEvict never re-enable the gate or underflow `opens`.
// 2. Terminal generation safety: BeginInvalidation closes `opens` before
//    CompleteInvalidation publishes `Terminal = UINT64_MAX`, so any reader that
//    observes `generation == Terminal` via acquire load and re-checks
//    `enabled()` is guaranteed to see `enabled() == false` (no stale reuse on
//    a frozen terminal generation).

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <pthread.h>

namespace {

// Exact implementation from src/engine/table_cache.h & src/engine/table_cache.cc:18-66.
struct ReuseShard {
    std::atomic<std::size_t> opens{0};
    std::atomic<std::uint64_t> generation{0};

    bool enabled(std::size_t capacity) const noexcept {
        return capacity != 0 && opens.load(std::memory_order_acquire) <= capacity;
    }

    void RecordOpen(std::size_t capacity) noexcept {
        auto count = opens.load(std::memory_order_relaxed);
        while (count <= capacity &&
               !opens.compare_exchange_weak(count, count + 1, std::memory_order_release,
                                            std::memory_order_relaxed)) {
        }
    }

    void RecordEvict(std::size_t capacity) noexcept {
        auto count = opens.load(std::memory_order_relaxed);
        while (count > 0 && count <= capacity &&
               !opens.compare_exchange_weak(count, count - 1, std::memory_order_release,
                                            std::memory_order_relaxed)) {
        }
    }

    std::uint64_t BeginInvalidation(std::size_t capacity) noexcept {
        constexpr auto Terminal = std::numeric_limits<std::uint64_t>::max();
        const auto observed = generation.load(std::memory_order_relaxed);
        if (observed >= Terminal - 1) {
#ifdef GENMC_INJECT_BUG
            // Deliberate bug for negative self-test: fail to close gate before Terminal.
#else
            opens.store(capacity + 1, std::memory_order_release);
#endif
        }
        return observed;
    }

    void CompleteInvalidation(std::uint64_t observed, std::size_t capacity) noexcept {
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

    void Invalidate(std::size_t capacity) noexcept {
        CompleteInvalidation(BeginInvalidation(capacity), capacity);
    }
};

constexpr std::size_t kCapacity = 1;
constexpr std::uint64_t kTerminal = std::numeric_limits<std::uint64_t>::max();

// Scenario 1: Saturation & Evict interaction.
ReuseShard g_cap_shard;

void* Opener1(void*) {
    g_cap_shard.RecordOpen(kCapacity);
    return nullptr;
}

void* Opener2(void*) {
    g_cap_shard.RecordOpen(kCapacity);
    return nullptr;
}

void* Evictor(void*) {
    g_cap_shard.RecordEvict(kCapacity);
    return nullptr;
}

// Scenario 2: Terminal generation closure vs concurrent reader hint install.
// Mirrors TableCache::FindSharedTable (`src/engine/table_cache.cc:148-170`):
// reader checks enabled(), reads generation, later re-checks enabled() and generation.
ReuseShard g_term_shard;

void* TerminalInvalidator(void*) {
    g_term_shard.Invalidate(kCapacity);
    return nullptr;
}

void* TerminalReader(void*) {
    const std::uint64_t gen = g_term_shard.generation.load(std::memory_order_acquire);
    if (gen == kTerminal) {
        // Once Terminal is published with release after opens.store(capacity+1, release),
        // an acquire load of Terminal must see enabled() == false.
        assert(!g_term_shard.enabled(kCapacity));
    }
    return nullptr;
}

}  // namespace

int main() {
#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 1
    // 1. Capacity gate monotonicity under concurrent opens + evict.
    {
        g_cap_shard.opens.store(0, std::memory_order_relaxed);
        g_cap_shard.generation.store(0, std::memory_order_relaxed);

        pthread_t t1, t2, t3;
        pthread_create(&t1, nullptr, Opener1, nullptr);
        pthread_create(&t2, nullptr, Opener2, nullptr);
        pthread_create(&t3, nullptr, Evictor, nullptr);
        pthread_join(t1, nullptr);
        pthread_join(t2, nullptr);
        pthread_join(t3, nullptr);

        const std::size_t final_opens = g_cap_shard.opens.load(std::memory_order_acquire);
        // Never underflows or exceeds capacity + 1.
        assert(final_opens <= kCapacity + 1);
        // Once saturated, RecordEvict must never reopen the gate.
        if (final_opens == kCapacity + 1) {
            g_cap_shard.RecordEvict(kCapacity);
            assert(!g_cap_shard.enabled(kCapacity));
            assert(g_cap_shard.opens.load(std::memory_order_acquire) == kCapacity + 1);
        }
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 2
    // 2. Terminal generation publication strictly follows gate closure.
    {
        g_term_shard.opens.store(0, std::memory_order_relaxed);
        g_term_shard.generation.store(kTerminal - 1, std::memory_order_relaxed);

        pthread_t inv1, inv2, rdr;
        pthread_create(&inv1, nullptr, TerminalInvalidator, nullptr);
        pthread_create(&inv2, nullptr, TerminalInvalidator, nullptr);
        pthread_create(&rdr, nullptr, TerminalReader, nullptr);
        pthread_join(inv1, nullptr);
        pthread_join(inv2, nullptr);
        pthread_join(rdr, nullptr);

        assert(g_term_shard.generation.load(std::memory_order_acquire) == kTerminal);
        assert(!g_term_shard.enabled(kCapacity));
    }
#endif

    return 0;
}

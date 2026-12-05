// GenMC weak-memory model checking harness for SuperVersionCache
// (`src/engine/super_version.h`, `src/engine/super_version.cc`).
//
// Proves under RC11 and IMM:
// 1. Dekker Release() vs Install()/SweepIdle(): seq_cst store of cached SV
//    paired with seq_cst version_number_ recheck guarantees zero leaked
//    SuperVersions, zero double-frees, and zero UAF during Reader release.
// 2. Concurrent exiting reader (~ThreadSlotRegistry) vs Shutdown() + immediate
//    TableCache destruction: SuperVersionSlot::teardown_mutex guarantees every
//    SuperVersion::pinned_tables Handle releases strictly BEFORE TableCache is
//    destroyed (the exact concurrency invariant fixed after adversarial review).

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <pthread.h>

namespace {

struct FakeSuperVersion {
    std::uint64_t version_number = 0;
    int payload = 0;
    std::atomic<std::uint32_t> refs{1};
    int* table_cache_alive = nullptr;
    int* freed_counter = nullptr;
};

void Unref(FakeSuperVersion* sv) {
    if (sv != nullptr && sv->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        // Simulate ~PinnedTableCache() -> ~TableCache::Handle() dereferencing TableCache.
        if (sv->table_cache_alive != nullptr) {
            assert(*sv->table_cache_alive == 1);
        }
        *sv->freed_counter += 1;
        std::free(sv);
    }
}

int g_in_use_sentinel = 0;
void* InUseSentinel() { return &g_in_use_sentinel; }

// --- Scenario 1: Dekker Release() vs Install() + SweepIdle() ---
struct DekkerState {
    std::atomic<std::uint64_t> version_number{1};
    std::atomic<void*> slot_ptr{nullptr};
    FakeSuperVersion* current = nullptr;
    FakeSuperVersion* checked_out = nullptr;
    int sv1_freed = 0;
    int sv2_freed = 0;
};

DekkerState g_dekker;

void* DekkerReaderRelease(void*) {
    FakeSuperVersion* const sv = g_dekker.checked_out;
    // Reader reads immutable payload while holding ref.
    assert(sv->payload == 111);

    const std::uint64_t lease_version = sv->version_number;
    if (lease_version != g_dekker.version_number.load(std::memory_order_acquire)) {
        g_dekker.slot_ptr.store(nullptr, std::memory_order_release);
        Unref(sv);
        return nullptr;
    }
#ifdef GENMC_INJECT_DEKKER_BUG
    // Deliberate bug for negative self-test: release/acquire breaks Dekker pair
    // and allows both Reader and Installer to miss each other -> leaked SV1.
    g_dekker.slot_ptr.store(sv, std::memory_order_release);
    if (lease_version != g_dekker.version_number.load(std::memory_order_acquire)) {
#else
    // Exact Dekker pair from src/engine/super_version.cc:210-219.
    g_dekker.slot_ptr.store(sv, std::memory_order_seq_cst);
    if (lease_version != g_dekker.version_number.load(std::memory_order_seq_cst)) {
#endif
        void* expected = sv;
        if (g_dekker.slot_ptr.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
            Unref(sv);
        }
    }
    return nullptr;
}

void* DekkerWriterInstall(void*) {
    auto* next = static_cast<FakeSuperVersion*>(std::malloc(sizeof(FakeSuperVersion)));
    next->version_number = 2;
    next->payload = 222;
    next->refs.store(1, std::memory_order_relaxed);
    next->table_cache_alive = nullptr;
    next->freed_counter = &g_dekker.sv2_freed;

    FakeSuperVersion* const previous = g_dekker.current;
    g_dekker.current = next;
#ifdef GENMC_INJECT_DEKKER_BUG
    g_dekker.version_number.store(2, std::memory_order_release);
    void* expected = g_dekker.slot_ptr.load(std::memory_order_acquire);
#else
    // Exact Install() + SweepIdleInternal() from src/engine/super_version.cc:157-162, 230-239.
    g_dekker.version_number.store(2, std::memory_order_seq_cst);
    void* expected = g_dekker.slot_ptr.load(std::memory_order_seq_cst);
#endif
    void* const in_use = InUseSentinel();
    while (expected != nullptr && expected != in_use) {
        if (g_dekker.slot_ptr.compare_exchange_weak(expected, nullptr, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
            Unref(static_cast<FakeSuperVersion*>(expected));
            break;
        }
    }
    Unref(previous);
    return nullptr;
}

// --- Scenario 2: Exiting Reader (~ThreadSlotRegistry) vs Shutdown() + ~TableCache ---
struct ShutdownState {
    std::atomic<void*> slot_ptr{nullptr};
    std::atomic<bool> detached{false};
    std::atomic<bool> db_destroyed{false};
    pthread_mutex_t teardown_mutex = PTHREAD_MUTEX_INITIALIZER;
    FakeSuperVersion* current = nullptr;
    int table_cache_alive = 1;
    int sv_freed = 0;
};

ShutdownState g_shutdown;

void* ExitingReaderThread(void*) {
    // Exact ~ThreadSlotRegistry() from src/engine/super_version.cc:24-32.
#ifndef GENMC_INJECT_SHUTDOWN_BUG
    pthread_mutex_lock(&g_shutdown.teardown_mutex);
#endif
    void* const prev = g_shutdown.slot_ptr.exchange(nullptr, std::memory_order_acq_rel);
    if (prev != nullptr) {
        Unref(static_cast<FakeSuperVersion*>(prev));
    }
    g_shutdown.detached.store(true, std::memory_order_release);
#ifndef GENMC_INJECT_SHUTDOWN_BUG
    pthread_mutex_unlock(&g_shutdown.teardown_mutex);
#endif
    return nullptr;
}

void* ShutdownEngineThread(void*) {
    // Exact SuperVersionCache::Shutdown() + ~DatabaseEngine() destroying TableCache.
#ifndef GENMC_INJECT_SHUTDOWN_BUG
    pthread_mutex_lock(&g_shutdown.teardown_mutex);
#endif
    void* const in_use = InUseSentinel();
    void* expected = g_shutdown.slot_ptr.load(std::memory_order_seq_cst);
    while (expected != nullptr && expected != in_use) {
        if (g_shutdown.slot_ptr.compare_exchange_weak(expected, nullptr, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
            Unref(static_cast<FakeSuperVersion*>(expected));
            break;
        }
    }
    g_shutdown.db_destroyed.store(true, std::memory_order_release);
#ifndef GENMC_INJECT_SHUTDOWN_BUG
    pthread_mutex_unlock(&g_shutdown.teardown_mutex);
#endif

    FakeSuperVersion* const previous = g_shutdown.current;
    g_shutdown.current = nullptr;
    Unref(previous);

    // ~DatabaseEngine() now destroys TableCache.
    g_shutdown.table_cache_alive = 0;
    return nullptr;
}

// --- Scenario 3: Full Acquire() -> read -> Release() racing with Install() + SweepIdle() ---
DekkerState g_lifecycle;

void* LifecycleReader(void*) {
    void* const in_use = InUseSentinel();
    void* const prev = g_lifecycle.slot_ptr.exchange(in_use, std::memory_order_acq_rel);
    if (prev == nullptr) {
        // SweepIdle won the idle SV1; clear sentinel back to empty (no UAF on SV1).
        g_lifecycle.slot_ptr.store(nullptr, std::memory_order_release);
        return nullptr;
    }
    auto* sv = static_cast<FakeSuperVersion*>(prev);
    assert(sv->payload == 111);
    const std::uint64_t lease_version = sv->version_number;
    if (lease_version != g_lifecycle.version_number.load(std::memory_order_acquire)) {
        g_lifecycle.slot_ptr.store(nullptr, std::memory_order_release);
        Unref(sv);
        return nullptr;
    }
    g_lifecycle.slot_ptr.store(sv, std::memory_order_seq_cst);
    if (lease_version != g_lifecycle.version_number.load(std::memory_order_seq_cst)) {
        void* expected = sv;
        if (g_lifecycle.slot_ptr.compare_exchange_strong(expected, nullptr,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
            Unref(sv);
        }
    }
    return nullptr;
}

void* LifecycleInstaller(void*) {
    auto* next = static_cast<FakeSuperVersion*>(std::malloc(sizeof(FakeSuperVersion)));
    next->version_number = 2;
    next->payload = 222;
    next->refs.store(1, std::memory_order_relaxed);
    next->table_cache_alive = nullptr;
    next->freed_counter = &g_lifecycle.sv2_freed;

    FakeSuperVersion* const previous = g_lifecycle.current;
    g_lifecycle.current = next;
    g_lifecycle.version_number.store(2, std::memory_order_seq_cst);
    void* const in_use = InUseSentinel();
    void* expected = g_lifecycle.slot_ptr.load(std::memory_order_seq_cst);
    while (expected != nullptr && expected != in_use) {
        if (g_lifecycle.slot_ptr.compare_exchange_weak(expected, nullptr, std::memory_order_acq_rel,
                                                       std::memory_order_acquire)) {
            Unref(static_cast<FakeSuperVersion*>(expected));
            break;
        }
    }
    Unref(previous);
    return nullptr;
}

}  // namespace

int main() {
#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 1
    // 1. Verify Dekker Release() vs Install() + SweepIdle().
    {
        auto* sv1 = static_cast<FakeSuperVersion*>(std::malloc(sizeof(FakeSuperVersion)));
        sv1->version_number = 1;
        sv1->payload = 111;
        sv1->refs.store(2, std::memory_order_relaxed);  // 1 for current_, 1 checked out by reader
        sv1->table_cache_alive = nullptr;
        sv1->freed_counter = &g_dekker.sv1_freed;

        g_dekker.version_number.store(1, std::memory_order_relaxed);
        g_dekker.slot_ptr.store(InUseSentinel(), std::memory_order_relaxed);
        g_dekker.current = sv1;
        g_dekker.checked_out = sv1;
        g_dekker.sv1_freed = 0;
        g_dekker.sv2_freed = 0;

        pthread_t r, w;
        pthread_create(&r, nullptr, DekkerReaderRelease, nullptr);
        pthread_create(&w, nullptr, DekkerWriterInstall, nullptr);
        pthread_join(r, nullptr);
        pthread_join(w, nullptr);

        // SV1 MUST be reclaimed strictly once (zero leaks, zero double-free)!
        assert(g_dekker.sv1_freed == 1);
        assert(g_dekker.slot_ptr.load(std::memory_order_acquire) == nullptr);
        Unref(g_dekker.current);
        assert(g_dekker.sv2_freed == 1);
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 2
    // 2. Verify ~ThreadSlotRegistry() vs Shutdown() + ~TableCache destruction.
    {
        auto* sv = static_cast<FakeSuperVersion*>(std::malloc(sizeof(FakeSuperVersion)));
        sv->version_number = 1;
        sv->payload = 333;
        sv->refs.store(2, std::memory_order_relaxed);  // 1 for current_, 1 idle in TLS slot
        sv->table_cache_alive = &g_shutdown.table_cache_alive;
        sv->freed_counter = &g_shutdown.sv_freed;

        g_shutdown.slot_ptr.store(sv, std::memory_order_relaxed);
        g_shutdown.detached.store(false, std::memory_order_relaxed);
        g_shutdown.db_destroyed.store(false, std::memory_order_relaxed);
        g_shutdown.current = sv;
        g_shutdown.table_cache_alive = 1;
        g_shutdown.sv_freed = 0;

        pthread_t exiting_reader, engine_shutdown;
        pthread_create(&exiting_reader, nullptr, ExitingReaderThread, nullptr);
        pthread_create(&engine_shutdown, nullptr, ShutdownEngineThread, nullptr);
        pthread_join(exiting_reader, nullptr);
        pthread_join(engine_shutdown, nullptr);

        assert(g_shutdown.sv_freed == 1);
        assert(g_shutdown.table_cache_alive == 0);
        assert(g_shutdown.detached.load(std::memory_order_acquire));
        assert(g_shutdown.db_destroyed.load(std::memory_order_acquire));
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 3
    // 3. Verify full Acquire() -> read -> Release() racing with Install() + SweepIdle().
    {
        auto* sv1 = static_cast<FakeSuperVersion*>(std::malloc(sizeof(FakeSuperVersion)));
        sv1->version_number = 1;
        sv1->payload = 111;
        sv1->refs.store(2, std::memory_order_relaxed);  // 1 for current_, 1 idle in TLS slot
        sv1->table_cache_alive = nullptr;
        sv1->freed_counter = &g_lifecycle.sv1_freed;

        g_lifecycle.version_number.store(1, std::memory_order_relaxed);
        g_lifecycle.slot_ptr.store(sv1, std::memory_order_relaxed);
        g_lifecycle.current = sv1;
        g_lifecycle.checked_out = nullptr;
        g_lifecycle.sv1_freed = 0;
        g_lifecycle.sv2_freed = 0;

        pthread_t r, w;
        pthread_create(&r, nullptr, LifecycleReader, nullptr);
        pthread_create(&w, nullptr, LifecycleInstaller, nullptr);
        pthread_join(r, nullptr);
        pthread_join(w, nullptr);

        assert(g_lifecycle.sv1_freed == 1);
        assert(g_lifecycle.slot_ptr.load(std::memory_order_acquire) == nullptr);
        Unref(g_lifecycle.current);
        assert(g_lifecycle.sv2_freed == 1);
    }
#endif

    return 0;
}

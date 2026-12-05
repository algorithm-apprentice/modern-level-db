// GenMC weak-memory model checking harness for DatabaseEngine::MultiGet's
// waiter-bit HelperCompletion protocol (`src/engine/database_read.cc:94-136`).
//
// Proves under RC11 and IMM:
// 1. All non-atomic helper result writes happen-before caller reads after Wait().
// 2. Zero stack use-after-return: freeing the HelperCompletion struct
//    immediately after Wait() returns triggers zero UAF across 100% of
//    interleavings (both zero-lock fast path and WaitingBit slow path).
// 3. Idempotent second Wait() (matching ~HelperWaiter()) and DropUnsubmitted()
//    (matching submission exception unwind) preserve all safety invariants.

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <genmc.h>
#include <pthread.h>

namespace {

// Exact waiter-bit protocol from src/engine/database_read.cc:94-136.
struct HelperCompletion {
    static constexpr std::size_t WaitingBit = 1;
    static constexpr std::size_t Unit = 2;

    std::atomic<std::size_t> state;
    pthread_mutex_t mutex;
    bool signaled;
    bool waited;

    void Init(std::size_t helpers) {
        state.store(helpers * Unit, std::memory_order_relaxed);
        pthread_mutex_init(&mutex, nullptr);
        signaled = false;
        waited = false;
    }

    void HelperDone() {
        const std::size_t prev = state.fetch_sub(Unit, std::memory_order_acq_rel);
#ifdef GENMC_INJECT_BUG
        // Deliberate bug for negative self-test: unconditionally lock/notify after
        // reaching 0 without checking WaitingBit -> races with caller free() -> UAF!
        if ((prev & ~WaitingBit) == Unit) {
            pthread_mutex_lock(&mutex);
            signaled = true;
            pthread_mutex_unlock(&mutex);
        }
#else
        if (prev == (Unit | WaitingBit)) {
            pthread_mutex_lock(&mutex);
            signaled = true;
            pthread_mutex_unlock(&mutex);
        }
#endif
    }

    void DropUnsubmitted(std::size_t unsubmitted) {
        state.fetch_sub(unsubmitted * Unit, std::memory_order_acq_rel);
    }

    void Wait() {
        if (waited) {
            return;
        }
        waited = true;
        std::size_t cur = state.load(std::memory_order_acquire);
        while (cur >= Unit) {
            if (state.compare_exchange_weak(cur, cur | WaitingBit, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                // Model cv.wait(lock, [&]{ return signaled; }) cleanly for GenMC:
                // acquire mutex, require signaled == true (assuming the wakeup
                // event occurred), then release mutex.
                pthread_mutex_lock(&mutex);
                const bool done = signaled;
                pthread_mutex_unlock(&mutex);
                __VERIFIER_assume(done);
                return;
            }
        }
    }
};

// --- Scenario 1: 2 helpers + caller Wait() + idempotent Wait() + immediate free() ---
HelperCompletion* g_comp1 = nullptr;
int g_results[2] = {0, 0};

void* Helper1(void*) {
    g_results[0] = 101;
    g_comp1->HelperDone();
    return nullptr;
}

void* Helper2(void*) {
    g_results[1] = 202;
    g_comp1->HelperDone();
    return nullptr;
}

// --- Scenario 2: 1 submitted helper + 1 dropped unsubmitted helper + immediate free() ---
HelperCompletion* g_comp2 = nullptr;
int g_partial_result = 0;

void* PartialHelper(void*) {
    g_partial_result = 303;
    g_comp2->HelperDone();
    return nullptr;
}

}  // namespace

int main() {
#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 1
    // Scenario 1: full 2-helper batch; caller frees HelperCompletion immediately
    // after Wait() returns (BEFORE pthread_join!) to prove zero stack UAF!
    {
        g_results[0] = 0;
        g_results[1] = 0;
        g_comp1 = static_cast<HelperCompletion*>(std::malloc(sizeof(HelperCompletion)));
        g_comp1->Init(2);

        pthread_t h1, h2;
        pthread_create(&h1, nullptr, Helper1, nullptr);
        pthread_create(&h2, nullptr, Helper2, nullptr);

        g_comp1->Wait();
        g_comp1->Wait();  // Idempotent second call from ~HelperWaiter().
        assert(g_results[0] == 101);
        assert(g_results[1] == 202);
        // Immediately destroy/free completion BEFORE helpers finish thread exit!
        // GenMC's built-in UAF detector proves no helper touches g_comp1 afterward.
        std::free(g_comp1);

        pthread_join(h1, nullptr);
        pthread_join(h2, nullptr);
    }
#endif

#if !defined(GENMC_SCENARIO) || GENMC_SCENARIO == 2
    // Scenario 2: submission failure unwind (1 running helper + 1 unsubmitted).
    {
        g_partial_result = 0;
        g_comp2 = static_cast<HelperCompletion*>(std::malloc(sizeof(HelperCompletion)));
        g_comp2->Init(2);

        pthread_t h;
        pthread_create(&h, nullptr, PartialHelper, nullptr);

        g_comp2->DropUnsubmitted(1);
        g_comp2->Wait();
        assert(g_partial_result == 303);
        std::free(g_comp2);

        pthread_join(h, nullptr);
    }
#endif

    return 0;
}

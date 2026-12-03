#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <latch>

#include "engine/read_worker_pool.h"

namespace modern_leveldb {
namespace {

TEST(ReadWorkerPoolTest, SpawnsLazilyCapsAtMaxWorkersAndRunsSubmittedTasks) {
    ReadWorkerPool pool;
    EXPECT_EQ(pool.worker_count(), 0U);

    pool.EnsureWorkers(3);
    EXPECT_EQ(pool.worker_count(), 3U);

    // Smaller or equal requests are idempotent.
    pool.EnsureWorkers(2);
    EXPECT_EQ(pool.worker_count(), 3U);

    constexpr int TaskCount = 24;
    std::atomic<int> sum{0};
    std::latch done(TaskCount);
    for (int i = 1; i <= TaskCount; ++i) {
        pool.Submit([&, i] {
            sum.fetch_add(i, std::memory_order_relaxed);
            done.count_down();
        });
    }
    done.wait();
    EXPECT_EQ(sum.load(std::memory_order_relaxed), TaskCount * (TaskCount + 1) / 2);

    // Requests above MaxWorkers are clamped to MaxWorkers.
    pool.EnsureWorkers(ReadWorkerPool::MaxWorkers + 10);
    EXPECT_EQ(pool.worker_count(), ReadWorkerPool::MaxWorkers);
}

}  // namespace
}  // namespace modern_leveldb

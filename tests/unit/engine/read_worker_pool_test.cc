#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <cstddef>
#include <latch>
#include <thread>
#include <vector>

#include "engine/read_worker_pool.h"

namespace modern_leveldb {
namespace {

TEST(ReadWorkerPoolTest, SpawnsLazilyCapsAtMaxWorkersAndRunsSubmittedTasks) {
    ReadWorkerPool pool;
    EXPECT_EQ(pool.worker_count(), 0U);

    // Zero request hits the atomic fast path without spawning any worker.
    pool.EnsureWorkers(0);
    EXPECT_EQ(pool.worker_count(), 0U);

    pool.EnsureWorkers(3);
    EXPECT_EQ(pool.worker_count(), 3U);

    // Smaller or equal requests are idempotent via the atomic fast path.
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

    // Subsequent submissions at MaxWorkers reuse existing workers cleanly.
    std::latch extra(4);
    for (int i = 0; i < 4; ++i) {
        pool.Submit([&] { extra.count_down(); });
    }
    extra.wait();
    EXPECT_EQ(pool.worker_count(), ReadWorkerPool::MaxWorkers);
}

TEST(ReadWorkerPoolTest, ScalesOnDemandUnderConcurrentSaturationWithoutExceedingCap) {
    ReadWorkerPool pool;
    // Concurrent EnsureWorkers race settles at exact target.
    constexpr std::size_t Racers = 8;
    std::barrier race_start(Racers);
    std::vector<std::thread> racers;
    for (std::size_t i = 0; i < Racers; ++i) {
        racers.emplace_back([&] {
            race_start.arrive_and_wait();
            pool.EnsureWorkers(1);
        });
    }
    for (auto& racer : racers) {
        racer.join();
    }
    EXPECT_EQ(pool.worker_count(), 1U);

    // Four tasks synchronizing on a 4-way barrier require the pool to scale
    // beyond its initial 1 worker on demand (otherwise they would deadlock).
    std::barrier four_way(4);
    std::latch all_done(4);
    for (int i = 0; i < 4; ++i) {
        pool.Submit([&] {
            four_way.arrive_and_wait();
            all_done.count_down();
        });
    }
    all_done.wait();
    EXPECT_GE(pool.worker_count(), 4U);
    EXPECT_LE(pool.worker_count(), ReadWorkerPool::MaxWorkers);

    // Burst beyond MaxWorkers never spawns more than MaxWorkers threads.
    constexpr std::size_t Burst = ReadWorkerPool::MaxWorkers + 8;
    std::latch burst_done(Burst);
    for (std::size_t i = 0; i < Burst; ++i) {
        pool.Submit([&] { burst_done.count_down(); });
    }
    burst_done.wait();
    EXPECT_LE(pool.worker_count(), ReadWorkerPool::MaxWorkers);
}

}  // namespace
}  // namespace modern_leveldb

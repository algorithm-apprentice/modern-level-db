#ifndef MODERN_LEVELDB_ENGINE_READ_WORKER_POOL_H_
#define MODERN_LEVELDB_ENGINE_READ_WORKER_POOL_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace modern_leveldb {

// Lazy, bounded database-wide worker pool shared across concurrent MultiGet
// calls. Workers are spawned on demand up to MaxWorkers (15 helpers + 1 caller
// = 16 concurrent readers) and joined cleanly on destruction.
class ReadWorkerPool final {
public:
    static constexpr std::size_t MaxWorkers = 15;

    ReadWorkerPool() = default;
    ReadWorkerPool(const ReadWorkerPool&) = delete;
    ReadWorkerPool& operator=(const ReadWorkerPool&) = delete;
    ReadWorkerPool(ReadWorkerPool&&) = delete;
    ReadWorkerPool& operator=(ReadWorkerPool&&) = delete;
    ~ReadWorkerPool();

    // Spawns helper threads up to min(desired, MaxWorkers). Callers must invoke
    // EnsureWorkers(>= 1) before calling Submit().
    void EnsureWorkers(std::size_t desired);
    // Enqueues a non-empty, non-throwing callable for worker execution, scaling
    // workers lazily up to MaxWorkers when concurrent callers saturate the pool.
    void Submit(std::function<void()> task);
    [[nodiscard]] std::size_t worker_count() const noexcept;

private:
    void SpawnToLocked(std::size_t target);
    void Run();

    std::atomic<std::size_t> worker_count_{0};
    mutable std::mutex mutex_;
    std::condition_variable available_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::jthread> workers_;
    std::size_t active_workers_ = 0;
    bool stopping_ = false;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_READ_WORKER_POOL_H_

#include "engine/read_worker_pool.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <mutex>
#include <utility>

namespace modern_leveldb {

ReadWorkerPool::~ReadWorkerPool() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        queue_.clear();
    }
    available_.notify_all();
    workers_.clear();
    worker_count_.store(0, std::memory_order_release);
}

void ReadWorkerPool::SpawnToLocked(std::size_t target) {
    workers_.reserve(target);
    while (workers_.size() < target) {
        workers_.emplace_back([this] { Run(); });
        worker_count_.store(workers_.size(), std::memory_order_release);
    }
}

void ReadWorkerPool::EnsureWorkers(std::size_t desired) {
    const std::size_t target = std::min(desired, MaxWorkers);
    if (worker_count_.load(std::memory_order_acquire) >= target) {
        return;
    }
    const std::lock_guard lock(mutex_);
    SpawnToLocked(target);
}

void ReadWorkerPool::Submit(std::function<void()> task) {
    {
        const std::lock_guard lock(mutex_);
        if (workers_.size() < MaxWorkers) {
            const std::size_t needed = std::min(active_workers_ + queue_.size() + 1, MaxWorkers);
            SpawnToLocked(needed);
        }
        queue_.push_back(std::move(task));
    }
    available_.notify_one();
}

std::size_t ReadWorkerPool::worker_count() const noexcept {
    return worker_count_.load(std::memory_order_acquire);
}

void ReadWorkerPool::Run() {
    bool was_active = false;
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            if (was_active) {
                --active_workers_;
                was_active = false;
            }
            available_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            // ~ReadWorkerPool always sets stopping_ under mutex_ before notifying,
            // so waking with !stopping_ guarantees !queue_.empty().
            if (stopping_) {
                return;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
            ++active_workers_;
            was_active = true;
        }
        task();
    }
}

}  // namespace modern_leveldb

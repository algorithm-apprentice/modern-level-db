#include "engine/read_worker_pool.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <mutex>
#include <stop_token>
#include <utility>

namespace modern_leveldb {

ReadWorkerPool::~ReadWorkerPool() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        queue_.clear();
    }
    for (auto& worker : workers_) {
        worker.request_stop();
    }
    available_.notify_all();
    workers_.clear();
}

void ReadWorkerPool::EnsureWorkers(std::size_t desired) {
    const std::size_t target = std::min(desired, MaxWorkers);
    const std::lock_guard lock(mutex_);
    if (workers_.size() >= target) {
        return;
    }
    workers_.reserve(target);
    while (workers_.size() < target) {
        workers_.emplace_back([this](std::stop_token stop_token) { Run(stop_token); });
    }
}

void ReadWorkerPool::Submit(std::function<void()> task) {
    {
        const std::lock_guard lock(mutex_);
        queue_.push_back(std::move(task));
    }
    available_.notify_one();
}

std::size_t ReadWorkerPool::worker_count() const {
    const std::lock_guard lock(mutex_);
    return workers_.size();
}

void ReadWorkerPool::Run(std::stop_token stop_token) {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            available_.wait(lock, stop_token, [this] { return stopping_ || !queue_.empty(); });
            // ~ReadWorkerPool always sets stopping_ under mutex_ before requesting stop,
            // so waking with !stopping_ guarantees !queue_.empty().
            if (stopping_) {
                return;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task();
    }
}

}  // namespace modern_leveldb

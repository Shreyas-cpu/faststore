#include "faststore/ThreadPool.hpp"

#include <algorithm>
#include <utility>

namespace faststore {

ThreadPool::ThreadPool(std::size_t threads, std::size_t queueCapacity)
    : capacity_(std::max<std::size_t>(1, queueCapacity)) {
    threads = std::max<std::size_t>(1, threads);
    workers_.reserve(threads);
    try {
        for (std::size_t i = 0; i < threads; ++i) {
            workers_.emplace_back([this] { workerLoop(); });
        }
    } catch (...) {
        // The destructor won't run for a half-built object, and destroying a
        // joinable std::thread terminates the program.
        shutdown();
        throw;
    }
}

ThreadPool::~ThreadPool() { shutdown(); }

bool ThreadPool::submit(Job job) {
    {
        std::unique_lock lock(mutex_);
        // The predicate is checked again after every wake-up, because a condition
        // variable may wake spuriously or lose the race for the free slot.
        notFull_.wait(lock, [this] { return stopping_ || queue_.size() < capacity_; });
        if (stopping_) {
            return false;
        }
        queue_.push(std::move(job));
    }
    notEmpty_.notify_one();  // after unlocking, so the worker doesn't wake just to wait
    return true;
}

void ThreadPool::shutdown() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    notEmpty_.notify_all();
    notFull_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

void ThreadPool::workerLoop() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            notEmpty_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                return;  // stopping, and everything queued has been run
            }
            job = std::move(queue_.front());
            queue_.pop();
        }
        notFull_.notify_one();
        job();  // never under the lock, or only one job could run at a time
    }
}

}  // namespace faststore

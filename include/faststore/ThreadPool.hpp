#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace faststore {

// A fixed number of worker threads fed by a bounded queue.
//
// The bound gives back-pressure: when the workers fall behind, submit() waits
// instead of letting the queue grow without limit. Jobs must never call submit()
// themselves: with a full queue and every worker waiting, nobody would be left to
// empty it.
class ThreadPool {
public:
    using Job = std::function<void()>;

    ThreadPool(std::size_t threads, std::size_t queueCapacity);
    ~ThreadPool();  // calls shutdown()
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Waits while the queue is full. Returns false once shutdown has begun.
    bool submit(Job job);

    // Stops accepting jobs, runs the ones already queued, joins every thread.
    // Safe to call twice, but only from the owning thread.
    void shutdown();

private:
    void workerLoop();

    const std::size_t capacity_;
    std::mutex mutex_;                  // guards queue_ and stopping_
    std::condition_variable notEmpty_;  // workers wait here
    std::condition_variable notFull_;   // submit() waits here
    std::queue<Job> queue_;
    bool stopping_ = false;
    std::vector<std::thread> workers_;  // last: threads start after the rest exists
};

}  // namespace faststore

#include "faststore/ThreadPool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace faststore {
namespace {

TEST(ThreadPoolTest, RunsAllSubmittedJobs) {
    constexpr int kJobs = 200;
    ThreadPool pool(4, 16);

    std::mutex mu;
    std::condition_variable cv;
    std::vector<int> counts(kJobs, 0);
    int done = 0;

    for (int i = 0; i < kJobs; ++i) {
        ASSERT_TRUE(pool.submit([&, i] {
            std::lock_guard<std::mutex> lock(mu);
            counts[i] += 1;
            ++done;
            if (done == kJobs) {
                cv.notify_one();
            }
        }));
    }

    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return done == kJobs; });
    }

    for (int i = 0; i < kJobs; ++i) {
        EXPECT_EQ(counts[i], 1);
    }
}

TEST(ThreadPoolTest, FullQueueBlocksSubmitUntilSpaceOpens) {
    // 1 worker, capacity 2: holding the worker lets us fill the queue cleanly.
    ThreadPool pool(1, 2);

    std::promise<void> workerStarted;
    std::promise<void> releaseWorker;
    std::shared_future<void> gate = releaseWorker.get_future().share();

    ASSERT_TRUE(pool.submit([&] {
        workerStarted.set_value();
        gate.wait();
    }));
    workerStarted.get_future().wait();

    std::atomic<int> extraJobsDone{0};
    ASSERT_TRUE(pool.submit([&] { extraJobsDone.fetch_add(1); }));
    ASSERT_TRUE(pool.submit([&] { extraJobsDone.fetch_add(1); }));

    // Queue is now full; the next submit must block.
    std::promise<void> producerEntering;
    std::promise<bool> submitReturned;
    std::future<bool> submitReturnedFuture = submitReturned.get_future();

    std::promise<void> blockedJobRan;
    std::future<void> blockedJobRanFuture = blockedJobRan.get_future();

    std::thread producer([&] {
        producerEntering.set_value();
        const bool ok = pool.submit([&] {
            extraJobsDone.fetch_add(1);
            blockedJobRan.set_value();
        });
        submitReturned.set_value(ok);
    });

    producerEntering.get_future().wait();
    // Bounded negative check: submit cannot complete while the worker is gated and queue is full.
    EXPECT_EQ(submitReturnedFuture.wait_for(std::chrono::milliseconds(30)),
              std::future_status::timeout);

    releaseWorker.set_value();
    EXPECT_TRUE(submitReturnedFuture.get());
    blockedJobRanFuture.wait();
    producer.join();

    pool.shutdown();
    EXPECT_EQ(extraJobsDone.load(), 3);
}

TEST(ThreadPoolTest, ShutdownDrainsQueuedJobsAndIsIdempotent) {
    constexpr int kQueuedJobs = 12;
    ThreadPool pool(1, 16);

    std::promise<void> workerStarted;
    std::promise<void> releaseWorker;
    std::shared_future<void> gate = releaseWorker.get_future().share();

    std::atomic<int> completed{0};
    ASSERT_TRUE(pool.submit([&] {
        workerStarted.set_value();
        gate.wait();
        completed.fetch_add(1);
    }));
    workerStarted.get_future().wait();

    for (int i = 0; i < kQueuedJobs; ++i) {
        ASSERT_TRUE(pool.submit([&] { completed.fetch_add(1); }));
    }

    releaseWorker.set_value();
    pool.shutdown();
    EXPECT_EQ(completed.load(), 1 + kQueuedJobs);

    // Calling shutdown a second time from the owning thread must be a safe no-op.
    pool.shutdown();
    EXPECT_EQ(completed.load(), 1 + kQueuedJobs);
}

TEST(ThreadPoolTest, DestructorCallsShutdownAndDrainsQueue) {
    constexpr int kJobs = 20;
    std::atomic<int> completed{0};
    {
        ThreadPool pool(2, 32);
        for (int i = 0; i < kJobs; ++i) {
            ASSERT_TRUE(pool.submit([&] { completed.fetch_add(1); }));
        }
    }
    EXPECT_EQ(completed.load(), kJobs);
}

TEST(ThreadPoolTest, SubmitAfterShutdownReturnsFalseAndUnblocksWaitingSubmit) {
    {
        ThreadPool pool(2, 4);
        pool.shutdown();

        bool ran = false;
        EXPECT_FALSE(pool.submit([&] { ran = true; }));
        EXPECT_FALSE(ran);
    }

    // Also verify a producer blocked on a full queue wakes up and gets false when shutdown begins.
    ThreadPool pool(1, 1);
    std::promise<void> workerStarted;
    std::promise<void> releaseWorker;
    std::shared_future<void> gate = releaseWorker.get_future().share();

    ASSERT_TRUE(pool.submit([&] {
        workerStarted.set_value();
        gate.wait();
    }));
    workerStarted.get_future().wait();

    std::atomic<int> queuedRan{0};
    ASSERT_TRUE(pool.submit([&] { queuedRan.fetch_add(1); }));

    std::promise<void> producerEntering;
    std::promise<bool> submitResult;
    std::future<bool> submitFuture = submitResult.get_future();
    std::atomic<bool> rejectedJobRan{false};

    std::thread producer([&] {
        producerEntering.set_value();
        const bool ok = pool.submit([&] { rejectedJobRan.store(true); });
        submitResult.set_value(ok);
    });

    producerEntering.get_future().wait();

    // Release the worker only after the blocked submit() returns due to shutdown().
    std::thread unblocker([&] {
        EXPECT_FALSE(submitFuture.get());
        releaseWorker.set_value();
    });

    pool.shutdown();
    unblocker.join();
    producer.join();

    EXPECT_EQ(queuedRan.load(), 1);
    EXPECT_FALSE(rejectedJobRan.load());
}

TEST(ThreadPoolTest, SeveralProducersSubmitConcurrentlyWithBackpressure) {
    constexpr int kProducers = 4;
    constexpr int kJobsPerProducer = 250;
    constexpr int kTotalJobs = kProducers * kJobsPerProducer;

    // Small queue capacity forces producers to contend and block repeatedly.
    ThreadPool pool(4, 8);

    std::promise<void> startGo;
    std::shared_future<void> startFuture = startGo.get_future().share();

    std::mutex mu;
    std::vector<int> seen(kTotalJobs, 0);
    std::atomic<int> completed{0};
    std::vector<std::thread> producers;
    producers.reserve(kProducers);

    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            startFuture.wait();
            for (int j = 0; j < kJobsPerProducer; ++j) {
                const int id = p * kJobsPerProducer + j;
                EXPECT_TRUE(pool.submit([&, id] {
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        seen[id] += 1;
                    }
                    completed.fetch_add(1);
                }));
            }
        });
    }

    startGo.set_value();
    for (auto& t : producers) {
        t.join();
    }

    pool.shutdown();
    EXPECT_EQ(completed.load(), kTotalJobs);
    for (int i = 0; i < kTotalJobs; ++i) {
        EXPECT_EQ(seen[i], 1);
    }
}

}  // namespace
}  // namespace faststore

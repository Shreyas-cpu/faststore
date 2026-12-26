#include "faststore/AccessLog.hpp"

#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

namespace faststore {
namespace {

constexpr std::size_t kMaxPendingBytes = 1024 * 1024;
constexpr std::chrono::milliseconds kExitWait{500};

void writeAll(std::string_view text) {
    while (!text.empty()) {
        const ssize_t n = ::write(STDERR_FILENO, text.data(), text.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return;  // nowhere left to report a broken log
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
}

}  // namespace

struct AccessLog::Shared {
    std::mutex mutex;
    std::condition_variable changed;
    std::string pending;        // guarded by mutex, like everything below
    std::uint64_t dropped = 0;
    bool stopping = false;
    bool finished = false;
};

AccessLog::AccessLog(bool enabled) {
    if (enabled) {
        shared_ = std::make_shared<Shared>();
        std::thread([shared = shared_] { run(shared); }).detach();
    }
}

AccessLog::~AccessLog() {
    if (shared_) {
        std::unique_lock lock(shared_->mutex);
        shared_->stopping = true;
        shared_->changed.notify_all();
        shared_->changed.wait_for(lock, kExitWait, [this] { return shared_->finished; });
    }
}

void AccessLog::write(std::string line) {
    if (!shared_) {
        return;
    }
    {
        std::lock_guard lock(shared_->mutex);
        if (shared_->pending.size() + line.size() > kMaxPendingBytes) {
            ++shared_->dropped;
            return;
        }
        shared_->pending += line;
    }
    shared_->changed.notify_one();
}

void AccessLog::run(const std::shared_ptr<Shared>& shared) {
    std::string batch;
    std::unique_lock lock(shared->mutex);
    for (;;) {
        shared->changed.wait(lock, [&] { return shared->stopping || !shared->pending.empty(); });
        if (shared->pending.empty()) {
            shared->finished = true;
            shared->changed.notify_all();
            return;
        }
        batch.clear();
        batch.swap(shared->pending);
        const std::uint64_t dropped = std::exchange(shared->dropped, 0);
        lock.unlock();  // the slow part happens without the lock
        if (dropped > 0) {
            batch += "log: dropped " + std::to_string(dropped) + " lines, the reader is too slow\n";
        }
        writeAll(batch);
        lock.lock();
    }
}

}  // namespace faststore

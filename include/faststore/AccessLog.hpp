#pragma once

#include <memory>
#include <string>

namespace faststore {

// Writes log lines to stderr from its own thread, so a stalled log reader (a full
// pipe, a paused terminal) can never block a worker. The waiting text is bounded:
// when it is full, new lines are dropped and counted.
class AccessLog {
public:
    explicit AccessLog(bool enabled);
    ~AccessLog();  // waits briefly for the remaining lines, never forever
    AccessLog(const AccessLog&) = delete;
    AccessLog& operator=(const AccessLog&) = delete;

    bool enabled() const { return static_cast<bool>(shared_); }
    void write(std::string line);

private:
    struct Shared;
    static void run(const std::shared_ptr<Shared>& shared);

    // Shared with the thread, because a thread stuck in write() can't be joined and
    // may outlive this object.
    std::shared_ptr<Shared> shared_;
};

}  // namespace faststore

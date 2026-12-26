#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "faststore/Connection.hpp"
#include "faststore/ThreadPool.hpp"
#include "faststore/UniqueFd.hpp"

namespace faststore {

// One thread that waits on epoll and hands ready connections to the thread pool.
//
// Who owns what:
// - Only the loop thread touches connections_, so the map needs no lock.
// - EPOLLONESHOT disables a socket after one event, so at most one job per
//   connection exists. The worker re-arms it when it is done.
// - A job and the timeout sweep can still meet, so both take the connection's mutex.
class EventLoop {
public:
    // Opens the listening socket. SIGINT and SIGTERM must already be blocked in every
    // thread, because they are read through a signalfd. Throws std::system_error.
    explicit EventLoop(ServerContext& context);
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    std::uint16_t port() const { return port_; }

    // Runs until SIGINT or SIGTERM, then lets active transfers finish for a few seconds.
    void run();

private:
    using ConnectionPtr = std::shared_ptr<Connection>;

    void openListener();
    void watch(int fd, std::uint64_t id);
    void acceptClients();
    void pauseAccepting(bool pause);
    void dispatch(std::uint64_t id);
    void serve(std::uint64_t id, Connection& connection);  // runs on a worker
    void reportClosed(std::uint64_t id);                    // runs on a worker
    void collectClosed();
    void sweep(Clock::time_point now);
    void beginDrain();
    void forget(std::uint64_t id);

    ServerContext& context_;
    UniqueFd epoll_;
    UniqueFd listener_;
    UniqueFd wakeup_;  // eventfd: a worker closed something
    UniqueFd signals_;
    std::uint16_t port_ = 0;
    bool acceptPaused_ = false;
    Clock::time_point drainDeadline_;

    std::uint64_t nextId_;
    std::unordered_map<std::uint64_t, ConnectionPtr> connections_;

    std::mutex closedMutex_;
    std::vector<std::uint64_t> closedIds_;  // guarded by closedMutex_

    ThreadPool pool_;  // last: destroyed first, so no job outlives the members above
};

}  // namespace faststore

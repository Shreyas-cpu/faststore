#include "faststore/EventLoop.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <exception>
#include <new>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace faststore {
namespace {

// epoll stores one number per descriptor. Connections use an id that is never reused:
// a descriptor number is, and a late event could then hit the wrong client.
constexpr std::uint64_t kListenerId = 0;
constexpr std::uint64_t kWakeupId = 1;
constexpr std::uint64_t kSignalId = 2;
constexpr std::uint64_t kFirstConnectionId = 3;

constexpr int kMaxAcceptsPerTurn = 256;
constexpr std::size_t kQueueCapacity = 1024;
constexpr std::chrono::milliseconds kSweepInterval{500};
constexpr std::chrono::seconds kDrainTime{5};

[[noreturn]] void fail(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

UniqueFd checked(int fd, const char* what) {
    if (fd < 0) {
        fail(what);
    }
    return UniqueFd(fd);
}

std::size_t workerCount(const Config& config) {
    return config.threads > 0 ? config.threads : std::max(1U, std::thread::hardware_concurrency());
}

}  // namespace

EventLoop::EventLoop(ServerContext& context)
    : context_(context),
      epoll_(checked(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
      wakeup_(checked(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd")),
      nextId_(kFirstConnectionId),
      pool_(workerCount(context.config), kQueueCapacity) {
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    signals_ = checked(::signalfd(-1, &signals, SFD_NONBLOCK | SFD_CLOEXEC), "signalfd");

    openListener();
    watch(listener_.get(), kListenerId);
    watch(wakeup_.get(), kWakeupId);
    watch(signals_.get(), kSignalId);
}

EventLoop::~EventLoop() = default;

void EventLoop::openListener() {
    const Config& config = context_.config;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.port);
    if (::inet_pton(AF_INET, config.host.c_str(), &address.sin_addr) != 1) {
        errno = EINVAL;
        fail("--host must be an IPv4 address");
    }
    listener_ = checked(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), "socket");
    const int on = 1;  // lets a restarted server reuse the port straight away
    if (::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0) {
        fail("setsockopt");
    }
    if (::bind(listener_.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
        fail("bind");
    }
    if (::listen(listener_.get(), SOMAXCONN) != 0) {
        fail("listen");
    }
    socklen_t size = sizeof address;
    if (::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &size) != 0) {
        fail("getsockname");
    }
    port_ = ntohs(address.sin_port);
}

void EventLoop::watch(int fd, std::uint64_t id) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = id;
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event) != 0) {
        fail("epoll_ctl");
    }
}

void EventLoop::run() {
    std::array<epoll_event, 256> events;
    Clock::time_point lastSweep = Clock::now();

    for (;;) {
        const int count = ::epoll_wait(epoll_.get(), events.data(), static_cast<int>(events.size()),
                                       static_cast<int>(kSweepInterval.count()));
        if (count < 0 && errno != EINTR) {
            fail("epoll_wait");
        }
        for (int i = 0; i < count; ++i) {
            const std::uint64_t id = events[static_cast<std::size_t>(i)].data.u64;
            if (id == kListenerId) {
                try {
                    acceptClients();
                } catch (const std::bad_alloc&) {
                    pauseAccepting(true);  // the next sweep tries again
                }
            } else if (id == kWakeupId) {
                collectClosed();
            } else if (id == kSignalId) {
                signalfd_siginfo info;
                while (::read(signals_.get(), &info, sizeof info) > 0) {
                }
                if (context_.draining.load()) {
                    pool_.shutdown();  // second signal: stop without waiting
                    return;
                }
                beginDrain();
            } else {
                dispatch(id);
            }
        }

        const Clock::time_point now = Clock::now();
        if (now - lastSweep >= kSweepInterval) {
            lastSweep = now;
            sweep(now);
        }
        if (context_.draining.load() && (connections_.empty() || now >= drainDeadline_)) {
            pool_.shutdown();
            return;
        }
    }
}

void EventLoop::acceptClients() {
    for (int i = 0; i < kMaxAcceptsPerTurn && listener_; ++i) {
        sockaddr_in address{};
        socklen_t size = sizeof address;
        UniqueFd client(::accept4(listener_.get(), reinterpret_cast<sockaddr*>(&address), &size,
                                  SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!client) {
            if (errno == EINTR || errno == ECONNABORTED) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                // Usually out of descriptors. The waiting client keeps the listener
                // "ready", so without a pause we would spin at 100% CPU.
                pauseAccepting(true);
            }
            return;
        }
        if (connections_.size() >= context_.config.maxConnections) {
            constexpr std::string_view reply =
                "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 31\r\nConnection: close\r\n"
                "Content-Type: application/json\r\nX-Content-Type-Options: nosniff\r\n"
                "Retry-After: 1\r\n\r\n{\"error\":\"Service Unavailable\"}";
            // Best effort: this thread must never wait for one client.
            if (::send(client.get(), reply.data(), reply.size(), MSG_NOSIGNAL | MSG_DONTWAIT) > 0) {
                ::shutdown(client.get(), SHUT_WR);
            }
            continue;
        }

        const int on = 1;  // send small replies at once instead of waiting for more data
        ::setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        char peer[INET_ADDRSTRLEN] = "?";
        ::inet_ntop(AF_INET, &address.sin_addr, peer, sizeof peer);

        const int fd = client.get();
        const std::uint64_t id = nextId_++;
        connections_.emplace(id, std::make_shared<Connection>(std::move(client), peer, context_));
        epoll_event event{};
        event.events = EPOLLIN | EPOLLONESHOT;
        event.data.u64 = id;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event) != 0) {
            forget(id);
        }
    }
}

void EventLoop::pauseAccepting(bool pause) {
    if (!listener_ || acceptPaused_ == pause) {
        return;
    }
    epoll_event event{};
    event.events = pause ? 0U : static_cast<std::uint32_t>(EPOLLIN);
    event.data.u64 = kListenerId;
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, listener_.get(), &event) == 0) {
        acceptPaused_ = pause;
    }
}

void EventLoop::dispatch(std::uint64_t id) {
    const auto found = connections_.find(id);
    if (found == connections_.end()) {
        return;
    }
    // The job shares ownership, so the sweep can drop the connection safely meanwhile.
    // submit() waits when the queue is full: that is the back-pressure.
    try {
        pool_.submit([this, id, connection = found->second] {
            std::lock_guard lock(connection->mutex());
            if (!connection->closed()) {
                serve(id, *connection);
            }
        });
    } catch (const std::bad_alloc&) {
        // No job was queued and EPOLLONESHOT has disabled the socket, so nothing would
        // ever wake this client again. Drop it and keep serving the others.
        forget(id);
    }
}

void EventLoop::serve(std::uint64_t id, Connection& connection) {
    Connection::Action action = Connection::Action::Close;
    try {
        action = connection.onReady();
    } catch (const std::exception&) {
        // Out of memory, for example. Lose this client, not the server.
    }
    if (action != Connection::Action::Close) {
        epoll_event event{};
        event.events = EPOLLONESHOT | static_cast<std::uint32_t>(
            action == Connection::Action::WantRead ? EPOLLIN : EPOLLOUT);
        event.data.u64 = id;
        // From here on another worker may get this connection. It waits for our lock.
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, connection.fd(), &event) == 0) {
            return;
        }
    }
    connection.close();  // also removes the socket from epoll
    reportClosed(id);
}

void EventLoop::reportClosed(std::uint64_t id) {
    bool first = false;
    {
        std::lock_guard lock(closedMutex_);
        first = closedIds_.empty();
        closedIds_.push_back(id);
    }
    if (first) {  // otherwise a wake-up is already on its way
        const std::uint64_t one = 1;
        while (::write(wakeup_.get(), &one, sizeof one) < 0 && errno == EINTR) {
        }
    }
}

void EventLoop::collectClosed() {
    std::uint64_t ignored = 0;
    while (::read(wakeup_.get(), &ignored, sizeof ignored) < 0 && errno == EINTR) {
    }
    std::vector<std::uint64_t> ids;
    {
        std::lock_guard lock(closedMutex_);
        ids.swap(closedIds_);
    }
    for (const std::uint64_t id : ids) {
        connections_.erase(id);
    }
}

void EventLoop::forget(std::uint64_t id) {
    const auto found = connections_.find(id);
    if (found != connections_.end()) {
        {
            std::lock_guard lock(found->second->mutex());
            found->second->close();
        }
        connections_.erase(found);
    }
}

void EventLoop::sweep(Clock::time_point now) {
    pauseAccepting(false);
    const bool draining = context_.draining.load();
    for (const auto& entry : connections_) {
        Connection* const connection = entry.second.get();
        const std::unique_lock lock(connection->mutex(), std::try_to_lock);
        // Not locked means a worker is busy with it right now, so it isn't idle.
        if (lock && !connection->closed() &&
            (connection->timedOut(now) || (draining && connection->idle()))) {
            connection->abort();
        }
    }
}

void EventLoop::beginDrain() {
    context_.draining.store(true);
    drainDeadline_ = Clock::now() + kDrainTime;
    listener_.reset();  // no new clients; closing also removes it from epoll
    sweep(Clock::now());
}

}  // namespace faststore

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

#include "faststore/AccessLog.hpp"
#include "faststore/Config.hpp"
#include "faststore/FileStore.hpp"
#include "faststore/HttpParser.hpp"
#include "faststore/UniqueFd.hpp"

namespace faststore {

using Clock = std::chrono::steady_clock;

// Counters for /metrics. They are independent, so relaxed ordering is enough.
struct Metrics {
    std::atomic<std::uint64_t> connectionsOpen{0};
    std::atomic<std::uint64_t> connectionsTotal{0};
    std::atomic<std::uint64_t> requests{0};
    std::atomic<std::uint64_t> bytesSent{0};
    std::atomic<std::uint64_t> bytesReceived{0};
    Clock::time_point started = Clock::now();
};

// Everything the connections share. Read-only after start-up, apart from the
// atomics and FileStore, which is thread-safe.
struct ServerContext {
    explicit ServerContext(Config c)
        : config(std::move(c)), store(config.root), log(config.accessLog) {}

    const Config config;
    FileStore store;
    Metrics metrics;
    AccessLog log;
    std::string uiPage;
    std::atomic<std::size_t> listingBytes{0};  // memory held by /files replies in progress
    std::atomic<bool> draining{false};  // shutting down: finish, then close
};

// One client connection, written as a state machine. A partial read or write is
// normal: progress is kept in the members, and the next event continues from there.
//
// Locking: whoever calls anything here must hold mutex().
class Connection {
public:
    enum class Action { WantRead, WantWrite, Close };

    Connection(UniqueFd socket, std::string peer, ServerContext& context);
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    std::mutex& mutex() { return mutex_; }
    int fd() const { return socket_.get(); }
    bool closed() const { return !socket_; }

    // Does as much work as possible without waiting on the socket, up to a fixed
    // budget, then says which event to wait for.
    Action onReady();

    // Closes the socket and throws away an unfinished upload.
    void close();

    // Called regularly by the timeout sweep.
    bool timedOut(Clock::time_point now);

    // Ends the connection from the loop thread. Only the socket is shut down here: that
    // wakes a worker, which does the closing. Deleting a large temp file can be slow,
    // and the loop thread must never wait for the disk.
    void abort();

    // Between requests, with nothing half-received.
    bool idle() const { return state_ == State::ReadingHeaders && in_.empty(); }

private:
    enum class State { ReadingHeaders, SendingContinue, ReadingBody, SendingResponse, Lingering };
    enum class Io { Done, Blocked, BudgetSpent, Failed };

    // One step per state. nullopt-like behaviour is expressed by `again`.
    Action stepHeaders(bool& again);
    Action stepBody(bool& again);
    Action stepSend(bool& again);
    Action stepLinger();

    void handleRequest(HttpRequest request);
    void handleFile(const HttpRequest& request, std::string_view name);
    void sendFile(const HttpRequest& request, std::string_view name);
    void startUpload(const HttpRequest& request, std::string_view name);
    void storeBody(const char* data, std::size_t size);
    void finishUpload();
    bool authorized(const HttpRequest& request) const;
    std::string metricsText() const;

    void respond(int status, std::string_view type, std::string_view body, std::string_view extra = {});
    void respondError(int status, std::string_view extra = {});
    void respondErrno(int error);
    void startResponse(int status, std::uint64_t length, std::string_view headers);

    Io flushOutput();
    Io transferFile();
    void requestDone();
    void logRequest(bool complete);
    void releaseListing();
    void progressed(std::atomic<std::uint64_t>& counter, std::size_t bytes);

    std::mutex mutex_;
    UniqueFd socket_;
    const std::string peer_;
    ServerContext& context_;
    State state_ = State::ReadingHeaders;

    // Input. Holds headers, or the start of a body or of the next request.
    std::string in_;
    std::size_t scanned_ = 0;  // how much of in_ was already searched for the header end

    // Current request.
    std::string method_;
    std::string path_;
    std::string corsHeaders_;
    bool keepAlive_ = false;
    bool requestActive_ = false;  // started, but not yet logged
    bool unreadInput_ = false;  // we answered without reading everything the client sent
    int status_ = 0;
    std::uint64_t responseBytes_ = 0;
    Clock::time_point requestStart_;

    // Output: a small header/body string, then optionally part of a file.
    std::string out_;
    std::size_t outPos_ = 0;
    std::size_t listingReserved_ = 0;  // our share of ServerContext::listingBytes
    UniqueFd file_;
    off_t fileOffset_ = 0;
    std::uint64_t fileRemaining_ = 0;
    bool useSendfile_;

    // Upload.
    Upload upload_;
    std::uint64_t bodyRemaining_ = 0;

    // Fairness and timeouts.
    std::size_t budget_ = 0;  // bytes this connection may still move in this turn
    bool aborted_ = false;
    bool requestsQueued_ = false;  // in_ holds complete requests, so it isn't a slow header
    int unsentBytes_ = 0;          // in the kernel's send buffer at the last sweep
    Clock::time_point lastProgress_;
    Clock::time_point phaseStart_;  // first header byte, or start of lingering
};

}  // namespace faststore

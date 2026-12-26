#include "faststore/Connection.hpp"

#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <utility>

namespace faststore {
namespace {

constexpr std::size_t kTurnBudget = 1024 * 1024;  // bytes per turn, so nobody hogs a worker
constexpr std::size_t kBufferSize = 64 * 1024;    // on the worker's stack, not per connection
constexpr int kMaxRequestsPerTurn = 32;
constexpr std::chrono::seconds kLingerTime{5};
constexpr std::size_t kMaxListingBytes = 64 * 1024 * 1024;  // for all clients together

constexpr std::string_view kJson = "application/json";
constexpr std::string_view kFilesPrefix = "/files/";

const char* reasonPhrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 416: return "Range Not Satisfiable";
        case 431: return "Request Header Fields Too Large";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        case 507: return "Insufficient Storage";
        default: return "Internal Server Error";
    }
}

bool wouldBlock(int error) { return error == EAGAIN || error == EWOULDBLOCK; }

// recv() that retries when a signal interrupts it.
ssize_t receive(int fd, char* buffer, std::size_t size) {
    ssize_t n;
    do {
        n = ::recv(fd, buffer, size, 0);
    } while (n < 0 && errno == EINTR);
    return n;
}

// Compares every byte even after a mismatch. Stopping early would let an attacker
// guess the token one character at a time by measuring the reply time.
bool sameSecret(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        difference = static_cast<unsigned char>(difference | (a[i] ^ b[i]));
    }
    return difference == 0;
}

bool startsWithBearer(std::string_view value) {
    constexpr std::string_view scheme = "bearer ";
    if (value.size() < scheme.size()) {
        return false;
    }
    for (std::size_t i = 0; i < scheme.size(); ++i) {
        const char c = value[i];
        if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c) != scheme[i]) {
            return false;
        }
    }
    return true;
}

// Methods allowed on a path, or empty if the path does not exist.
std::string_view allowedMethods(std::string_view path) {
    if (path.substr(0, kFilesPrefix.size()) == kFilesPrefix) {
        return "GET, HEAD, PUT, DELETE, OPTIONS";
    }
    if (path == "*") {
        return "GET, HEAD, PUT, DELETE, OPTIONS";
    }
    if (path == "/" || path == "/files" || path == "/health" || path == "/metrics") {
        return "GET, HEAD, OPTIONS";
    }
    return {};
}

}  // namespace

Connection::Connection(UniqueFd socket, std::string peer, ServerContext& context)
    : socket_(std::move(socket)),
      peer_(std::move(peer)),
      context_(context),
      requestStart_(Clock::now()),
      useSendfile_(context.config.useSendfile),
      lastProgress_(requestStart_),
      phaseStart_(requestStart_) {
    context_.metrics.connectionsOpen.fetch_add(1, std::memory_order_relaxed);
    context_.metrics.connectionsTotal.fetch_add(1, std::memory_order_relaxed);
}

Connection::~Connection() { close(); }

void Connection::close() {
    if (closed()) {
        return;
    }
    if (requestActive_) {
        logRequest(false);
    }
    releaseListing();
    socket_.reset();
    file_.reset();
    upload_ = Upload{};  // removes the temp file of an unfinished upload
    context_.metrics.connectionsOpen.fetch_sub(1, std::memory_order_relaxed);
}

void Connection::abort() {
    aborted_ = true;
    ::shutdown(socket_.get(), SHUT_RDWR);
}

bool Connection::timedOut(Clock::time_point now) {
    if (state_ == State::Lingering) {
        return now - phaseStart_ > kLingerTime;
    }
    // Measured from the first byte, so sending one byte now and then doesn't help.
    if (state_ == State::ReadingHeaders && !in_.empty() && !requestsQueued_ &&
        now - phaseStart_ > std::chrono::seconds(context_.config.headerTimeoutSeconds)) {
        return true;
    }
    // A slow reader empties the kernel's buffer long before epoll says "writable"
    // again. That is progress too, although we haven't sent anything new.
    int unsent = 0;
    if (state_ == State::SendingResponse && ::ioctl(socket_.get(), SIOCOUTQ, &unsent) == 0) {
        if (unsent < unsentBytes_) {
            lastProgress_ = now;
        }
        unsentBytes_ = unsent;
    }
    return now - lastProgress_ > std::chrono::seconds(context_.config.idleTimeoutSeconds);
}

void Connection::progressed(std::atomic<std::uint64_t>& counter, std::size_t bytes) {
    counter.fetch_add(bytes, std::memory_order_relaxed);
    lastProgress_ = Clock::now();
}

Connection::Action Connection::onReady() {
    if (aborted_) {
        return Action::Close;
    }
    budget_ = kTurnBudget;
    requestsQueued_ = false;
    int finished = 0;
    for (;;) {
        bool again = false;
        Action action = Action::Close;
        const State before = state_;
        switch (state_) {
            case State::ReadingHeaders: action = stepHeaders(again); break;
            case State::ReadingBody: action = stepBody(again); break;
            case State::SendingContinue:
            case State::SendingResponse: action = stepSend(again); break;
            case State::Lingering: return stepLinger();
        }
        if (!again) {
            return action;
        }
        if (before == State::SendingResponse && state_ == State::ReadingHeaders) {
            if (in_.empty()) {
                return Action::WantRead;
            }
            // More requests are already in in_. No read event will announce them, but
            // "writable" fires at once, which puts us at the back of the queue.
            if (++finished >= kMaxRequestsPerTurn) {
                requestsQueued_ = true;
                return Action::WantWrite;
            }
        }
    }
}

// ---------------------------------------------------------------- reading

Connection::Action Connection::stepHeaders(bool& again) {
    const std::size_t limit = context_.config.maxHeaderBytes;
    const std::size_t end = findHeadEnd(in_, scanned_);
    scanned_ = in_.size();

    if (end != std::string::npos && end <= limit) {
        requestStart_ = Clock::now();
        ParseResult result = parseRequestHead(std::string_view(in_).substr(0, end));
        in_.erase(0, end);
        scanned_ = 0;
        method_ = std::move(result.request.method);
        path_ = std::move(result.request.path);
        corsHeaders_.clear();
        unreadInput_ = false;
        keepAlive_ = false;
        requestActive_ = true;
        status_ = 0;
        responseBytes_ = 0;
        if (result.kind == ParseResult::Kind::Error) {
            unreadInput_ = true;  // we can't tell where this request ends
            respondError(result.status);
        } else {
            result.request.method = method_;
            result.request.path = path_;
            handleRequest(std::move(result.request));
        }
        again = true;
        return Action::Close;
    }
    if (end != std::string::npos || in_.size() >= limit) {
        requestStart_ = Clock::now();
        method_.clear();
        path_.clear();
        corsHeaders_.clear();
        keepAlive_ = false;
        unreadInput_ = true;
        requestActive_ = true;
        respondError(431);
        again = true;
        return Action::Close;
    }

    char buffer[kBufferSize];
    const ssize_t n = receive(socket_.get(), buffer, std::min(sizeof buffer, limit - in_.size()));
    if (n < 0 && wouldBlock(errno)) {
        return Action::WantRead;
    }
    if (n <= 0) {
        return Action::Close;
    }
    if (in_.empty()) {
        phaseStart_ = Clock::now();
    }
    in_.append(buffer, static_cast<std::size_t>(n));
    progressed(context_.metrics.bytesReceived, static_cast<std::size_t>(n));
    again = true;
    return Action::WantRead;
}

Connection::Action Connection::stepBody(bool& again) {
    // Bytes that arrived together with the headers come first.
    if (!in_.empty()) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(in_.size(), bodyRemaining_));
        storeBody(in_.data(), n);
        in_.erase(0, n);
        again = true;
        return Action::WantRead;
    }

    char buffer[kBufferSize];
    while (budget_ > 0) {
        // Never read past the body: what follows belongs to the next request.
        const auto want = static_cast<std::size_t>(
            std::min<std::uint64_t>({sizeof buffer, budget_, bodyRemaining_}));
        const ssize_t n = receive(socket_.get(), buffer, want);
        if (n < 0 && wouldBlock(errno)) {
            return Action::WantRead;
        }
        if (n <= 0) {
            return Action::Close;  // cut off: close() removes the temp file
        }
        const auto got = static_cast<std::size_t>(n);
        progressed(context_.metrics.bytesReceived, got);
        budget_ -= got;
        storeBody(buffer, got);
        if (state_ != State::ReadingBody) {
            again = true;
            return Action::WantWrite;
        }
    }
    return Action::WantRead;
}

void Connection::storeBody(const char* data, std::size_t size) {
    bodyRemaining_ -= size;
    if (const int error = upload_.write(data, size)) {
        upload_ = Upload{};
        keepAlive_ = false;
        unreadInput_ = bodyRemaining_ > 0;
        respondErrno(error);
        return;
    }
    if (bodyRemaining_ == 0) {
        finishUpload();
    }
}

void Connection::finishUpload() {
    bool created = false;
    const int error = upload_.commit(created);
    upload_ = Upload{};
    if (error != 0) {
        respondErrno(error);
    } else if (created) {
        respond(201, kJson, R"({"status":"created"})");
    } else {
        respond(204, {}, {});
    }
}

// We answered before reading everything. Closing now would make the kernel send a
// reset, which can destroy our reply before the client reads it. So: say we are done
// sending, then read and drop what still arrives, for a limited time.
Connection::Action Connection::stepLinger() {
    char buffer[kBufferSize];
    while (budget_ > 0) {
        const ssize_t n = receive(socket_.get(), buffer, std::min(sizeof buffer, budget_));
        if (n < 0 && wouldBlock(errno)) {
            return Action::WantRead;
        }
        if (n <= 0) {
            return Action::Close;
        }
        budget_ -= static_cast<std::size_t>(n);
    }
    return Action::WantRead;
}

// ---------------------------------------------------------------- requests

void Connection::handleRequest(HttpRequest request) {
    context_.metrics.requests.fetch_add(1, std::memory_order_relaxed);
    const Config& config = context_.config;
    keepAlive_ = request.keepAlive;

    const auto origin = request.header("origin");
    const bool corsAllowed = origin && !config.corsOrigin.empty() && *origin == config.corsOrigin;
    if (corsAllowed) {
        corsHeaders_ = "Access-Control-Allow-Origin: " + config.corsOrigin +
                       "\r\nVary: Origin\r\n"
                       "Access-Control-Expose-Headers: ETag, Content-Range, Accept-Ranges\r\n";
    }

    const std::string_view allow = allowedMethods(request.path);
    const bool isFile = request.path.compare(0, kFilesPrefix.size(), kFilesPrefix) == 0;
    if (request.contentLength.value_or(0) > 0 && !(request.method == "PUT" && isFile)) {
        // We won't read this body, so the connection can't be reused.
        keepAlive_ = false;
        unreadInput_ = true;
        if (request.method != "PUT") {
            return respondError(413);
        }
    }
    if (allow.empty()) {
        return respondError(404);
    }
    const std::string allowHeader = "Allow: " + std::string(allow) + "\r\n";
    if (request.method == "OPTIONS") {
        std::string extra = allowHeader;
        if (corsAllowed) {
            extra += "Access-Control-Allow-Methods: GET, HEAD, PUT, DELETE, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Authorization, Content-Type, Range, If-Range\r\n"
                     "Access-Control-Max-Age: 600\r\n";
        }
        return respond(204, {}, {}, extra);
    }
    if (isFile) {
        const std::string name = request.path.substr(kFilesPrefix.size());
        return handleFile(request, name);
    }
    if (request.method != "GET" && request.method != "HEAD") {
        return respondError(405, allowHeader);
    }

    if (request.path == "/health") {
        return respond(200, kJson, R"({"status":"ok"})");
    }
    if (request.path == "/metrics") {
        return respond(200, "text/plain; version=0.0.4; charset=utf-8", metricsText());
    }
    if (request.path == "/files") {
        std::string json;
        if (const int error = context_.store.listJson(json)) {
            return respondErrno(error);
        }
        // Clients that ask for the list and never read it must not use up our memory.
        listingReserved_ = json.size();
        if (context_.listingBytes.fetch_add(json.size()) + json.size() > kMaxListingBytes) {
            releaseListing();
            return respondError(503, "Retry-After: 1\r\n");
        }
        return respond(200, kJson, json, "Cache-Control: no-store\r\n");
    }
    if (context_.uiPage.empty()) {
        return respondError(404);
    }
    // The page is self-contained, so nothing may be loaded from elsewhere.
    respond(200, "text/html; charset=utf-8", context_.uiPage,
            "Cache-Control: no-cache\r\nReferrer-Policy: no-referrer\r\n"
            "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; "
            "script-src 'unsafe-inline'; connect-src *; img-src data:; base-uri 'none'; "
            "form-action 'none'; frame-ancestors 'none'\r\n");
}

void Connection::handleFile(const HttpRequest& request, std::string_view name) {
    if (request.method == "GET" || request.method == "HEAD") {
        return sendFile(request, name);
    }
    const bool isPut = request.method == "PUT";
    if (!isPut && request.method != "DELETE") {
        return respondError(405, "Allow: " + std::string(allowedMethods(request.path)) + "\r\n");
    }
    if (!authorized(request)) {
        if (isPut) {
            keepAlive_ = false;
            unreadInput_ = request.contentLength.value_or(1) > 0;
        }
        return respondError(401, "WWW-Authenticate: Bearer\r\n");
    }
    if (isPut) {
        return startUpload(request, name);
    }
    const int error = context_.store.remove(name);
    return error != 0 ? respondErrno(error) : respond(204, {}, {});
}

void Connection::sendFile(const HttpRequest& request, std::string_view name) {
    OpenedFile file;
    if (const int error = context_.store.open(name, file)) {
        return respondErrno(error);
    }

    RangeResult range;
    const auto rangeHeader = request.header("range");
    const auto ifRange = request.header("if-range");
    // If-Range: "resume only if the file is still the one I started downloading".
    if (request.method == "GET" && rangeHeader && (!ifRange || *ifRange == file.etag)) {
        range = parseRange(*rangeHeader, file.size);
    }
    if (range.kind == RangeResult::Kind::Unsatisfiable) {
        return respondError(416, "Content-Range: bytes */" + std::to_string(file.size) + "\r\n");
    }

    std::string headers = "Content-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\nETag: " +
                          file.etag + "\r\nContent-Disposition: attachment; filename=\"" +
                          std::string(name) + "\"\r\n";
    std::uint64_t first = 0;
    std::uint64_t length = file.size;
    int status = 200;
    if (range.kind == RangeResult::Kind::Partial) {
        status = 206;
        first = range.range.first;
        length = range.range.length();
        headers += "Content-Range: bytes " + std::to_string(first) + '-' +
                   std::to_string(range.range.last) + '/' + std::to_string(file.size) + "\r\n";
    }
    startResponse(status, length, headers);
    if (request.method == "GET" && length > 0) {
        file_ = std::move(file.fd);
        fileOffset_ = static_cast<off_t>(first);
        fileRemaining_ = length;
    }
}

void Connection::startUpload(const HttpRequest& request, std::string_view name) {
    // Until the upload is accepted, assume we will not read the body.
    const bool reuse = keepAlive_;
    keepAlive_ = false;
    unreadInput_ = request.contentLength.value_or(1) > 0;

    if (!isValidFileName(name)) {
        return respondError(400);
    }
    if (!request.contentLength) {
        return respondError(411);
    }
    if (request.header("content-range")) {
        // Part of a file. Storing it as the whole file would destroy data (RFC 9110, 14.5).
        return respondError(400);
    }
    if (*request.contentLength > context_.config.maxUploadBytes) {
        return respondError(413);
    }
    if (const int error = context_.store.beginUpload(name, *request.contentLength, upload_)) {
        return respondErrno(error);
    }

    keepAlive_ = reuse;
    unreadInput_ = false;
    bodyRemaining_ = *request.contentLength;
    if (bodyRemaining_ == 0) {
        return finishUpload();
    }
    if (request.expectContinue && request.http11 && in_.empty()) {
        out_ = "HTTP/1.1 100 Continue\r\n\r\n";
        outPos_ = 0;
        state_ = State::SendingContinue;
    } else {
        state_ = State::ReadingBody;
    }
}

bool Connection::authorized(const HttpRequest& request) const {
    const std::string& token = context_.config.token;
    const auto value = request.header("authorization");
    return !token.empty() && value && startsWithBearer(*value) && sameSecret(value->substr(7), token);
}

std::string Connection::metricsText() const {
    const Metrics& m = context_.metrics;
    std::string out;
    const auto add = [&out](const char* name, const char* type, std::uint64_t value) {
        out += std::string("# TYPE ") + name + ' ' + type + '\n' + name + ' ' + std::to_string(value) + '\n';
    };
    add("faststore_connections_open", "gauge", m.connectionsOpen.load(std::memory_order_relaxed));
    add("faststore_connections_total", "counter", m.connectionsTotal.load(std::memory_order_relaxed));
    add("faststore_requests_total", "counter", m.requests.load(std::memory_order_relaxed));
    add("faststore_bytes_sent_total", "counter", m.bytesSent.load(std::memory_order_relaxed));
    add("faststore_bytes_received_total", "counter", m.bytesReceived.load(std::memory_order_relaxed));
    add("faststore_uptime_seconds", "gauge",
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - m.started).count()));
    return out;
}

// ---------------------------------------------------------------- responses

void Connection::startResponse(int status, std::uint64_t length, std::string_view headers) {
    if (context_.draining.load(std::memory_order_relaxed)) {
        keepAlive_ = false;
    }
    status_ = status;
    responseBytes_ = 0;
    out_ = "HTTP/1.1 " + std::to_string(status) + ' ' + reasonPhrase(status) + "\r\n";
    if (status != 204) {
        out_ += "Content-Length: " + std::to_string(length) + "\r\n";
    }
    out_ += keepAlive_ ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    out_ += "X-Content-Type-Options: nosniff\r\n";
    out_ += corsHeaders_;
    out_ += headers;
    out_ += "\r\n";
    outPos_ = 0;
    state_ = State::SendingResponse;
}

void Connection::respond(int status, std::string_view type, std::string_view body, std::string_view extra) {
    std::string headers(extra);
    if (!type.empty()) {
        headers += "Content-Type: " + std::string(type) + "\r\n";
    }
    startResponse(status, body.size(), headers);
    if (method_ != "HEAD") {
        out_ += body;
    }
}

void Connection::respondError(int status, std::string_view extra) {
    respond(status, kJson, "{\"error\":\"" + std::string(reasonPhrase(status)) + "\"}", extra);
}

void Connection::respondErrno(int error) {
    switch (error) {
        case ENOENT: return respondError(404);
        case EINVAL: return respondError(400);
        case EFBIG: return respondError(413);
        case ENOSPC:
        case EDQUOT: return respondError(507);
        case EMFILE:
        case ENFILE: return respondError(503);
        default: return respondError(500);
    }
}

// ---------------------------------------------------------------- sending

Connection::Action Connection::stepSend(bool& again) {
    Io result = flushOutput();
    if (result == Io::Done && state_ == State::SendingContinue) {
        state_ = State::ReadingBody;
        again = true;
        return Action::WantRead;
    }
    if (result == Io::Done && fileRemaining_ > 0) {
        result = transferFile();
    }
    if (result == Io::Failed) {
        return Action::Close;
    }
    if (result != Io::Done) {
        return Action::WantWrite;  // blocked, or our share of this turn is used up
    }

    requestDone();
    if (keepAlive_) {
        state_ = State::ReadingHeaders;
        scanned_ = 0;
        phaseStart_ = Clock::now();
        again = true;
        return Action::WantRead;
    }
    if (!unreadInput_ && in_.empty()) {
        return Action::Close;
    }
    ::shutdown(socket_.get(), SHUT_WR);
    state_ = State::Lingering;
    phaseStart_ = Clock::now();
    again = true;
    return Action::WantRead;
}

Connection::Io Connection::flushOutput() {
    while (outPos_ < out_.size()) {
        // MSG_MORE: the file follows, so let the kernel fill the packet.
        const int flags = MSG_NOSIGNAL | (fileRemaining_ > 0 ? MSG_MORE : 0);
        const ssize_t n = ::send(socket_.get(), out_.data() + outPos_, out_.size() - outPos_, flags);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return wouldBlock(errno) ? Io::Blocked : Io::Failed;
        }
        outPos_ += static_cast<std::size_t>(n);
        responseBytes_ += static_cast<std::uint64_t>(n);
        progressed(context_.metrics.bytesSent, static_cast<std::size_t>(n));
    }
    return Io::Done;
}

Connection::Io Connection::transferFile() {
    while (fileRemaining_ > 0) {
        if (budget_ == 0) {
            return Io::BudgetSpent;
        }
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(budget_, fileRemaining_));
        ssize_t n;
        if (useSendfile_) {
            // The kernel moves pages from the file cache to the socket itself.
            n = ::sendfile(socket_.get(), file_.get(), &fileOffset_, want);
            if (n < 0 && (errno == EINVAL || errno == ENOSYS)) {
                useSendfile_ = false;  // this filesystem can't do it
                continue;
            }
        } else {
            char buffer[kBufferSize];
            n = ::pread(file_.get(), buffer, std::min(want, sizeof buffer), fileOffset_);
            if (n > 0) {
                // If only part is sent, the rest is read again next time.
                n = ::send(socket_.get(), buffer, static_cast<std::size_t>(n), MSG_NOSIGNAL);
                fileOffset_ += n > 0 ? n : 0;
            }
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return wouldBlock(errno) ? Io::Blocked : Io::Failed;
        }
        if (n == 0) {
            return Io::Failed;  // the file shrank, so we can't send the promised length
        }
        const auto sent = static_cast<std::size_t>(n);
        fileRemaining_ -= sent;
        budget_ -= sent;
        responseBytes_ += sent;
        progressed(context_.metrics.bytesSent, sent);
    }
    file_.reset();
    return Io::Done;
}

void Connection::requestDone() {
    out_.clear();
    if (out_.capacity() > kBufferSize) {
        std::string().swap(out_);  // clear() keeps the memory, and this client may now sit idle
    }
    outPos_ = 0;
    releaseListing();
    logRequest(true);
}

void Connection::releaseListing() {
    context_.listingBytes.fetch_sub(std::exchange(listingReserved_, 0));
}

void Connection::logRequest(bool complete) {
    requestActive_ = false;
    if (!context_.log.enabled()) {
        return;
    }
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - requestStart_).count();
    char tail[80];
    const int n = std::snprintf(tail, sizeof tail, " %d %llu %.1fms%s\n", status_,
                                static_cast<unsigned long long>(responseBytes_), ms,
                                complete ? "" : " aborted");
    std::string line = peer_ + ' ' + (method_.empty() ? "-" : method_) + ' ' +
                       (path_.empty() ? "-" : path_);
    line.append(tail, static_cast<std::size_t>(std::clamp(n, 0, static_cast<int>(sizeof tail) - 1)));
    context_.log.write(std::move(line));
}

}  // namespace faststore

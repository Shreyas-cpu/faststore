#include "faststore/HttpParser.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <system_error>

namespace faststore {

namespace {

unsigned char asUchar(char c) noexcept {
    return static_cast<unsigned char>(c);
}

bool isDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool isAlpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

char toLowerAscii(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool isOws(char c) noexcept {
    return c == ' ' || c == '\t';
}

// RFC 9110 Section 5.6.2 token character (tchar).
bool isTokenChar(char c) noexcept {
    if (isAlpha(c) || isDigit(c)) {
        return true;
    }
    switch (c) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

// RFC 9110 Section 5.5 field-value allows SP, HTAB, VCHAR, and obs-text (0x80-0xFF).
// Rejects NUL, bare CR, bare LF, and all other ASCII control characters.
bool isValidFieldValueChar(char c) noexcept {
    const unsigned char u = asUchar(c);
    if (u == '\t') {
        return true;
    }
    return u >= 0x20 && u != 0x7F;
}

bool isVchar(char c) noexcept {
    const unsigned char u = asUchar(c);
    return u >= 0x21 && u <= 0x7E;
}

std::string_view trimOws(std::string_view s) noexcept {
    while (!s.empty() && isOws(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isOws(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (toLowerAscii(a[i]) != toLowerAscii(b[i])) {
            return false;
        }
    }
    return true;
}

bool parseUint64Strict(std::string_view s, std::uint64_t& out) noexcept {
    if (s.empty()) {
        return false;
    }
    // std::from_chars does not skip whitespace or accept '+', so checking
    // ptr == end rejects any non-digit character as well as overflow.
    const char* begin = s.data();
    const char* end = begin + s.size();
    auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

// Range positions may be larger than any file. RFC 9110 has no upper limit for them, so
// a number that doesn't fit counts as "past the end" instead of as bad syntax.
bool parsePosition(std::string_view s, std::uint64_t& out) noexcept {
    if (s.empty() || !std::all_of(s.begin(), s.end(), isDigit)) {
        return false;
    }
    if (!parseUint64Strict(s, out)) {
        out = std::numeric_limits<std::uint64_t>::max();
    }
    return true;
}

bool isValidHost(std::string_view host) noexcept {
    return std::all_of(host.begin(), host.end(), [](char c) {
        return isAlpha(c) || isDigit(c) || std::string_view("-._~%!$&'()*+;=:[]").find(c) !=
                                               std::string_view::npos;
    });
}

ParseResult makeError(int status) {
    ParseResult res;
    res.kind = ParseResult::Kind::Error;
    res.status = status;
    return res;
}

}  // namespace

std::optional<std::string_view> HttpRequest::header(std::string_view lowerName) const {
    for (const auto& [name, value] : headers) {
        if (name == lowerName) {
            return std::string_view(value);
        }
    }
    return std::nullopt;
}

std::size_t findHeadEnd(std::string_view buffer, std::size_t from) {
    if (buffer.size() < 4) {
        return std::string_view::npos;
    }
    const std::size_t clamped = std::min(from, buffer.size());
    // Back up 3 bytes so a "\r\n\r\n" split across two reads is still found.
    const std::size_t start = clamped > 3 ? clamped - 3 : 0;
    const std::size_t pos = buffer.find("\r\n\r\n", start);
    if (pos == std::string_view::npos) {
        return std::string_view::npos;
    }
    return pos + 4;
}

ParseResult parseRequestHead(std::string_view head) {
    constexpr std::size_t kMaxHeaders = 100;

    if (head.size() < 4 || head.substr(head.size() - 4) != "\r\n\r\n") {
        return makeError(400);
    }

    // Strip the terminating empty line; every preceding line ends with "\r\n".
    const std::string_view body = head.substr(0, head.size() - 4);
    const std::size_t firstCrlf = body.find("\r\n");
    const std::string_view requestLine =
        (firstCrlf == std::string_view::npos) ? body : body.substr(0, firstCrlf);

    // Parse request-line: method SP request-target SP HTTP-version
    const std::size_t sp1 = requestLine.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
        return makeError(400);
    }
    const std::string_view method = requestLine.substr(0, sp1);
    for (char c : method) {
        if (!isTokenChar(c)) {
            return makeError(400);
        }
    }

    const std::size_t sp2 = requestLine.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) {
        return makeError(400);
    }
    const std::string_view target = requestLine.substr(sp1 + 1, sp2 - (sp1 + 1));
    if (target.empty()) {
        return makeError(400);
    }
    for (char c : target) {
        // Request-target must be printable ASCII VCHAR (rejects spaces, HTAB, CTLs).
        if (!isVchar(c)) {
            return makeError(400);
        }
    }

    const std::string_view version = requestLine.substr(sp2 + 1);
    HttpRequest req;
    if (version == "HTTP/1.1") {
        req.http11 = true;
    } else if (version == "HTTP/1.0") {
        req.http11 = false;
    } else {
        return makeError(400);
    }

    if (target == "*") {
        if (method != "OPTIONS") {
            return makeError(400);
        }
        req.path = "*";
    } else if (target.front() == '/') {
        const std::size_t qpos = target.find('?');
        req.path = std::string(qpos == std::string_view::npos ? target : target.substr(0, qpos));
    } else {
        return makeError(400);
    }
    req.method = std::string(method);

    // Parse header lines.
    std::size_t hostCount = 0;
    bool sawClose = false;
    bool sawKeepAlive = false;

    if (firstCrlf != std::string_view::npos) {
        std::size_t pos = firstCrlf + 2;
        while (pos <= body.size()) {
            const std::size_t nextCrlf = body.find("\r\n", pos);
            const std::string_view line = (nextCrlf == std::string_view::npos)
                                              ? body.substr(pos)
                                              : body.substr(pos, nextCrlf - pos);

            // Empty line inside the header block or obsolete line folding (leading SP/HTAB).
            if (line.empty() || isOws(line.front())) {
                return makeError(400);
            }

            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                return makeError(400);
            }

            const std::string_view rawName = line.substr(0, colon);
            std::string lowerName;
            lowerName.reserve(rawName.size());
            for (char c : rawName) {
                // Non-token characters include spaces/HTAB before ':' and CTLs.
                if (!isTokenChar(c)) {
                    return makeError(400);
                }
                lowerName.push_back(toLowerAscii(c));
            }

            const std::string_view rawVal = line.substr(colon + 1);
            for (char c : rawVal) {
                if (!isValidFieldValueChar(c)) {
                    return makeError(400);
                }
            }
            const std::string_view val = trimOws(rawVal);

            if (req.headers.size() >= kMaxHeaders) {
                return makeError(431);
            }

            if (lowerName == "host") {
                ++hostCount;
                if (hostCount > 1 || !isValidHost(val)) {
                    return makeError(400);
                }
            } else if (lowerName == "content-length") {
                if (req.contentLength.has_value()) {
                    return makeError(400);
                }
                std::uint64_t len = 0;
                if (!parseUint64Strict(val, len)) {
                    return makeError(400);
                }
                req.contentLength = len;
            } else if (lowerName == "transfer-encoding") {
                req.hasTransferEncoding = true;
            } else if (lowerName == "expect") {
                if (equalsIgnoreCase(val, "100-continue")) {
                    req.expectContinue = true;
                }
            } else if (lowerName == "connection") {
                std::size_t cpos = 0;
                while (cpos <= val.size()) {
                    const std::size_t comma = val.find(',', cpos);
                    const std::string_view item = trimOws(
                        comma == std::string_view::npos ? val.substr(cpos)
                                                        : val.substr(cpos, comma - cpos));
                    if (equalsIgnoreCase(item, "close")) {
                        sawClose = true;
                    } else if (equalsIgnoreCase(item, "keep-alive")) {
                        sawKeepAlive = true;
                    }
                    if (comma == std::string_view::npos) {
                        break;
                    }
                    cpos = comma + 1;
                }
            }

            req.headers.emplace_back(std::move(lowerName), std::string(val));

            if (nextCrlf == std::string_view::npos) {
                break;
            }
            pos = nextCrlf + 2;
        }
    }

    if (req.http11 && hostCount == 0) {
        return makeError(400);
    }

    // Reject both Content-Length and Transfer-Encoding with 400 (request smuggling)
    // before returning 501 for unsupported Transfer-Encoding.
    if (req.hasTransferEncoding && req.contentLength.has_value()) {
        return makeError(400);
    }
    if (req.hasTransferEncoding) {
        return makeError(501);
    }

    if (sawClose) {
        req.keepAlive = false;
    } else if (!req.http11 && sawKeepAlive) {
        req.keepAlive = true;
    } else {
        req.keepAlive = req.http11;
    }

    ParseResult res;
    res.kind = ParseResult::Kind::Ok;
    res.status = 200;
    res.request = std::move(req);
    return res;
}

RangeResult parseRange(std::string_view value, std::uint64_t fileSize) {
    RangeResult none;
    none.kind = RangeResult::Kind::None;

    value = trimOws(value);
    const std::size_t eq = value.find('=');
    if (eq == std::string_view::npos) {
        return none;
    }

    const std::string_view unit = value.substr(0, eq);
    if (!equalsIgnoreCase(unit, "bytes")) {
        return none;
    }

    const std::string_view spec = value.substr(eq + 1);
    const std::size_t dash = spec.find('-');
    if (dash == std::string_view::npos) {
        return none;
    }

    const std::string_view left = spec.substr(0, dash);
    const std::string_view right = spec.substr(dash + 1);
    if (left.empty() && right.empty()) {
        return none;
    }

    RangeResult unsat;
    unsat.kind = RangeResult::Kind::Unsatisfiable;

    if (left.empty()) {
        // Suffix range: "bytes=-n"
        std::uint64_t suffixLen = 0;
        if (!parsePosition(right, suffixLen)) {
            return none;
        }
        if (fileSize == 0 || suffixLen == 0) {
            return unsat;
        }
        RangeResult partial;
        partial.kind = RangeResult::Kind::Partial;
        partial.range.first = (suffixLen >= fileSize) ? 0 : (fileSize - suffixLen);
        partial.range.last = fileSize - 1;
        return partial;
    }

    std::uint64_t first = 0;
    if (!parsePosition(left, first)) {
        return none;
    }

    if (right.empty()) {
        // Open-ended range: "bytes=a-"
        if (first >= fileSize) {
            return unsat;
        }
        RangeResult partial;
        partial.kind = RangeResult::Kind::Partial;
        partial.range.first = first;
        partial.range.last = fileSize - 1;
        return partial;
    }

    // Closed range: "bytes=a-b"
    std::uint64_t last = 0;
    if (!parsePosition(right, last)) {
        return none;
    }
    if (first > last) {
        return none;
    }
    if (first >= fileSize) {
        return unsat;
    }

    RangeResult partial;
    partial.kind = RangeResult::Kind::Partial;
    partial.range.first = first;
    partial.range.last = std::min(last, fileSize - 1);
    return partial;
}

}  // namespace faststore

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace faststore {

// The request line and headers. The body is never stored here.
struct HttpRequest {
    std::string method;   // case-sensitive, as sent
    std::string path;     // target without the query string; always starts with '/' (or is "*")
    bool http11 = true;   // false for HTTP/1.0
    std::vector<std::pair<std::string, std::string>> headers;  // names lower-cased, values trimmed

    // Derived while parsing:
    std::optional<std::uint64_t> contentLength;
    bool hasTransferEncoding = false;
    bool expectContinue = false;
    bool keepAlive = true;  // HTTP/1.1: unless "close". HTTP/1.0: only if "keep-alive".

    // First header with this lower-case name, or nullopt.
    std::optional<std::string_view> header(std::string_view lowerName) const;
};

struct ParseResult {
    enum class Kind { Ok, Error };
    Kind kind = Kind::Error;
    int status = 400;   // the HTTP status to reply with when kind == Error
    HttpRequest request;
};

// Returns the index just past the "\r\n\r\n" that ends the header block, or npos.
// `from` is where the previous search stopped, so repeated calls stay linear. It
// is safe to pass the old buffer size: the function backs up 3 bytes itself.
std::size_t findHeadEnd(std::string_view buffer, std::size_t from);

// Parses one complete header block, including its final "\r\n\r\n". Never throws
// on bad input. Strict, because lenient parsing enables request smuggling.
// Error 400: malformed request line; version other than HTTP/1.0 or HTTP/1.1; bare
//   CR, bare LF, NUL or other control characters; missing/duplicate Host in HTTP/1.1;
//   whitespace before ':'; folded headers; empty or non-token header names; a target
//   that does not start with '/' (except "*" with OPTIONS); a non-digit, overflowing
//   or repeated Content-Length; both Content-Length and Transfer-Encoding.
// Error 501: Transfer-Encoding present (without Content-Length).
// Error 431: more than 100 headers.
ParseResult parseRequestHead(std::string_view head);

// One satisfiable byte range, inclusive at both ends.
struct ByteRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::uint64_t length() const { return last - first + 1; }
};

struct RangeResult {
    // None: no usable range, send the whole file with 200. This covers bad syntax,
    //       units other than bytes, and several ranges (RFC 9110 allows ignoring them).
    // Partial: send `range` with 206.   Unsatisfiable: reply 416.
    enum class Kind { None, Partial, Unsatisfiable };
    Kind kind = Kind::None;
    ByteRange range;
};

// Handles "bytes=a-b", "bytes=a-" and "bytes=-n". An end past EOF is clamped.
RangeResult parseRange(std::string_view value, std::uint64_t fileSize);

}  // namespace faststore

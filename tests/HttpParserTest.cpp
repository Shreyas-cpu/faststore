#include "faststore/HttpParser.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace faststore {
namespace {

// --- findHeadEnd ---

TEST(HttpParserFindHeadEnd, FindsTerminatorInSingleBuffer) {
    const std::string req = "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
    EXPECT_EQ(findHeadEnd(req, 0), req.size());
}

TEST(HttpParserFindHeadEnd, StopsAtEndOfHeadersWhenBodyFollows) {
    const std::string head = "PUT /files/a.bin HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\n";
    const std::string full = head + "body";
    EXPECT_EQ(findHeadEnd(full, 0), head.size());
}

TEST(HttpParserFindHeadEnd, ReturnsNposWhenIncomplete) {
    EXPECT_EQ(findHeadEnd("", 0), std::string_view::npos);
    EXPECT_EQ(findHeadEnd("\r\n\r", 0), std::string_view::npos);
    EXPECT_EQ(findHeadEnd("GET / HTTP/1.1\r\nHost: a\r\n", 0), std::string_view::npos);
}

TEST(HttpParserFindHeadEnd, HandlesSplitTerminatorsWithIncrementalFrom) {
    // Include a false partial "\r\n\r" sequence before the real "\r\n\r\n" terminator
    // to exercise the 3-byte lookback across chunk boundaries.
    const std::string head = "GET / HTTP/1.1\r\nX-Note: a\r\n\rX\r\n\r\n";
    const std::string full = head + "extra";

    // Feed one byte at a time, passing the previous buffer size as `from`.
    std::size_t prevSize = 0;
    std::size_t found = std::string_view::npos;
    for (std::size_t len = 1; len <= full.size(); ++len) {
        const std::size_t pos = findHeadEnd(std::string_view(full.data(), len), prevSize);
        if (len < head.size()) {
            EXPECT_EQ(pos, std::string_view::npos) << "false match at len=" << len;
        } else if (len == head.size()) {
            EXPECT_EQ(pos, head.size());
            found = pos;
        }
        prevSize = len;
    }
    EXPECT_EQ(found, head.size());

    // Explicitly verify each split point inside "\r\n\r\n".
    const std::string base = "GET / HTTP/1.1\r\nHost: a";
    const std::string tail = "\r\n\r\n";
    for (std::size_t split = 1; split < tail.size(); ++split) {
        std::string buf = base + tail.substr(0, split);
        const std::size_t oldSize = buf.size();
        EXPECT_EQ(findHeadEnd(buf, 0), std::string_view::npos);
        buf += tail.substr(split);
        EXPECT_EQ(findHeadEnd(buf, oldSize), buf.size());
    }
}

// --- Valid requests & header lookup ---

TEST(HttpParserRequest, ParsesValidHttp11GetWithQueryAndHeaders) {
    const std::string raw =
        "GET /files/report.txt?download=1&v=2 HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "X-Custom-One:   hello world  \r\n"
        "X-Empty:\r\n"
        "X-Empty-Spaces:   \r\n"
        "X-Dup: first\r\n"
        "x-dup: second\r\n"
        "\r\n";

    const ParseResult res = parseRequestHead(raw);
    ASSERT_EQ(res.kind, ParseResult::Kind::Ok);
    EXPECT_EQ(res.request.method, "GET");
    EXPECT_EQ(res.request.path, "/files/report.txt");
    EXPECT_TRUE(res.request.http11);
    EXPECT_TRUE(res.request.keepAlive);
    EXPECT_FALSE(res.request.contentLength.has_value());
    EXPECT_FALSE(res.request.hasTransferEncoding);
    EXPECT_FALSE(res.request.expectContinue);

    EXPECT_EQ(res.request.header("host"), "localhost:8080");
    EXPECT_EQ(res.request.header("x-custom-one"), "hello world");
    EXPECT_EQ(res.request.header("x-empty"), "");
    EXPECT_EQ(res.request.header("x-empty-spaces"), "");
    EXPECT_EQ(res.request.header("x-dup"), "first");
    EXPECT_FALSE(res.request.header("missing").has_value());
}

TEST(HttpParserRequest, PreservesMethodCaseAndParsesPutWithExpectAndLength) {
    const std::string raw =
        "PUT /files/big.bin HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Length: 4294967296\r\n"
        "Expect: 100-continue\r\n"
        "\r\n";

    const ParseResult res = parseRequestHead(raw);
    ASSERT_EQ(res.kind, ParseResult::Kind::Ok);
    EXPECT_EQ(res.request.method, "PUT");
    EXPECT_EQ(res.request.path, "/files/big.bin");
    ASSERT_TRUE(res.request.contentLength.has_value());
    EXPECT_EQ(*res.request.contentLength, 4294967296ULL);
    EXPECT_TRUE(res.request.expectContinue);
}

TEST(HttpParserRequest, AllowsAsteriskTargetOnlyWithOptions) {
    const ParseResult ok = parseRequestHead("OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_EQ(ok.kind, ParseResult::Kind::Ok);
    EXPECT_EQ(ok.request.method, "OPTIONS");
    EXPECT_EQ(ok.request.path, "*");

    const ParseResult badGet = parseRequestHead("GET * HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_EQ(badGet.kind, ParseResult::Kind::Error);
    EXPECT_EQ(badGet.status, 400);

    const ParseResult badOptions = parseRequestHead("OPTIONS *foo HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_EQ(badOptions.kind, ParseResult::Kind::Error);
    EXPECT_EQ(badOptions.status, 400);
}

TEST(HttpParserRequest, AllowsHttp10WithoutHost) {
    const ParseResult res = parseRequestHead("GET /health HTTP/1.0\r\n\r\n");
    ASSERT_EQ(res.kind, ParseResult::Kind::Ok);
    EXPECT_FALSE(res.request.http11);
    EXPECT_FALSE(res.request.keepAlive);
}

// --- Keep-alive rules ---

TEST(HttpParserRequest, EnforcesKeepAliveRulesForHttp11AndHttp10) {
    {
        const auto r = parseRequestHead("GET / HTTP/1.1\r\nHost: a\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_TRUE(r.request.keepAlive);
    }
    {
        const auto r = parseRequestHead("GET / HTTP/1.1\r\nHost: a\r\nConnection: keep-alive\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_TRUE(r.request.keepAlive);
    }
    {
        const auto r = parseRequestHead("GET / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_FALSE(r.request.keepAlive);
    }
    {
        const auto r = parseRequestHead("GET / HTTP/1.1\r\nHost: a\r\nConnection: keep-alive, CLOSE\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_FALSE(r.request.keepAlive);
    }
    {
        const auto r = parseRequestHead("GET / HTTP/1.0\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_FALSE(r.request.keepAlive);
    }
    {
        const auto r = parseRequestHead("GET / HTTP/1.0\r\nConnection: close\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_FALSE(r.request.keepAlive);
    }
    {
        const auto r = parseRequestHead("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n");
        ASSERT_EQ(r.kind, ParseResult::Kind::Ok);
        EXPECT_TRUE(r.request.keepAlive);
    }
}

// --- Error cases ---

TEST(HttpParserErrors, RejectsMalformedRequestLineAndVersionAndTarget) {
    const std::vector<std::string> badInputs = {
        "",
        "\r\n\r\n",
        "GET\r\nHost: a\r\n\r\n",
        "GET /\r\nHost: a\r\n\r\n",
        "GET  / HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET / extra HTTP/1.1\r\nHost: a\r\n\r\n",
        " GET / HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET / HTTP/1.1 \r\nHost: a\r\n\r\n",
        " / HTTP/1.1\r\nHost: a\r\n\r\n",
        "G@T / HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\n",  // missing final CRLF
        "GET / HTTP/1.2\r\nHost: a\r\n\r\n",
        "GET / HTTP/2.0\r\nHost: a\r\n\r\n",
        "GET / HTTP/0.9\r\nHost: a\r\n\r\n",
        "GET / http/1.1\r\nHost: a\r\n\r\n",
        "GET http://example.com/a HTTP/1.1\r\nHost: example.com\r\n\r\n",
        "GET relative/path HTTP/1.1\r\nHost: a\r\n\r\n",
    };

    for (const auto& input : badInputs) {
        const ParseResult res = parseRequestHead(input);
        EXPECT_EQ(res.kind, ParseResult::Kind::Error) << "input=" << input;
        EXPECT_EQ(res.status, 400) << "input=" << input;
    }
}

TEST(HttpParserErrors, RejectsBareCrLfNulAndControlCharacters) {
    const std::vector<std::string> badInputs = {
        "GET / HTTP/1.1\nHost: a\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\rb\r\n\r\n",
        "GET /a\rb HTTP/1.1\r\nHost: a\r\n\r\n",
        std::string("GET /a\0b HTTP/1.1\r\nHost: a\r\n\r\n", 31),
        std::string("GET / HTTP/1.1\r\nHost: a\0b\r\n\r\n", 29),
        "GET /a\x01" "b HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nX-Ctrl: \x1f\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nX-Del: \x7f\r\n\r\n",
    };

    for (const auto& input : badInputs) {
        const ParseResult res = parseRequestHead(input);
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 400);
    }
}

TEST(HttpParserErrors, RejectsMissingOrDuplicateHostInHttp11) {
    {
        const auto res = parseRequestHead("GET / HTTP/1.1\r\nX-Other: 1\r\n\r\n");
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 400);
    }
    {
        const auto res = parseRequestHead("GET / HTTP/1.1\r\nHost: a\r\nhost: a\r\n\r\n");
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 400);
    }
}

TEST(HttpParserErrors, RejectsBadHeaderNamesWhitespaceBeforeColonAndFolding) {
    const std::vector<std::string> badInputs = {
        "GET / HTTP/1.1\r\nHost: a\r\nX-Space : 1\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nX-Tab\t: 1\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nX-Fold: 1\r\n 2\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nX-Fold: 1\r\n\t2\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\n: empty\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nNoColonLine\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nBad Name: 1\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nBad(Name): 1\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nBad/Name: 1\r\n\r\n",
    };

    for (const auto& input : badInputs) {
        const ParseResult res = parseRequestHead(input);
        EXPECT_EQ(res.kind, ParseResult::Kind::Error) << "input=" << input;
        EXPECT_EQ(res.status, 400) << "input=" << input;
    }
}

TEST(HttpParserErrors, RejectsBadOverflowingAndDuplicateContentLength) {
    const std::vector<std::string> badInputs = {
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: \r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: abc\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: -5\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: +5\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 12a\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 1 2\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 18446744073709551616\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 99999999999999999999999\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nContent-Length: 10\r\n\r\n",
        "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\ncontent-length: 5\r\n\r\n",
    };

    for (const auto& input : badInputs) {
        const ParseResult res = parseRequestHead(input);
        EXPECT_EQ(res.kind, ParseResult::Kind::Error) << "input=" << input;
        EXPECT_EQ(res.status, 400) << "input=" << input;
    }
}

TEST(HttpParserErrors, RejectsContentLengthWithTransferEncodingAs400AndTeAloneAs501) {
    {
        const auto res = parseRequestHead(
            "PUT /files/a HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n");
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 400);
    }
    {
        const auto res = parseRequestHead(
            "PUT /files/a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n");
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 400);
    }
    {
        const auto res = parseRequestHead(
            "PUT /files/a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n");
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 501);
    }
    {
        const auto res = parseRequestHead(
            "POST /files/a HTTP/1.1\r\nHost: a\r\ntransfer-encoding: gzip\r\n\r\n");
        EXPECT_EQ(res.kind, ParseResult::Kind::Error);
        EXPECT_EQ(res.status, 501);
    }
}

TEST(HttpParserErrors, RejectsMoreThan100HeadersWith431) {
    auto buildWithHeaderCount = [](int count) {
        std::string req = "GET / HTTP/1.1\r\nHost: a\r\n";
        for (int i = 1; i < count; ++i) {
            req += "X-H-" + std::to_string(i) + ": 1\r\n";
        }
        req += "\r\n";
        return req;
    };

    const ParseResult ok100 = parseRequestHead(buildWithHeaderCount(100));
    EXPECT_EQ(ok100.kind, ParseResult::Kind::Ok);

    const ParseResult err101 = parseRequestHead(buildWithHeaderCount(101));
    EXPECT_EQ(err101.kind, ParseResult::Kind::Error);
    EXPECT_EQ(err101.status, 431);
}

// --- parseRange ---

TEST(HttpParserRange, ParsesExplicitOpenEndedAndSuffixRanges) {
    {
        const auto r = parseRange("bytes=0-0", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 0u);
        EXPECT_EQ(r.range.last, 0u);
        EXPECT_EQ(r.range.length(), 1u);
    }
    {
        const auto r = parseRange("bytes=2-5", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 2u);
        EXPECT_EQ(r.range.last, 5u);
        EXPECT_EQ(r.range.length(), 4u);
    }
    {
        const auto r = parseRange("bytes=4-", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 4u);
        EXPECT_EQ(r.range.last, 9u);
        EXPECT_EQ(r.range.length(), 6u);
    }
    {
        const auto r = parseRange("bytes=-3", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 7u);
        EXPECT_EQ(r.range.last, 9u);
        EXPECT_EQ(r.range.length(), 3u);
    }
    {
        const auto r = parseRange("bytes=-10", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 0u);
        EXPECT_EQ(r.range.last, 9u);
        EXPECT_EQ(r.range.length(), 10u);
    }
}

TEST(HttpParserRange, ClampsEndAndSuffixLongerThanFile) {
    {
        const auto r = parseRange("bytes=5-999", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 5u);
        EXPECT_EQ(r.range.last, 9u);
    }
    {
        const auto r = parseRange("bytes=0-18446744073709551615", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 0u);
        EXPECT_EQ(r.range.last, 9u);
    }
    {
        const auto r = parseRange("bytes=-50", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 0u);
        EXPECT_EQ(r.range.last, 9u);
    }
    {
        const auto r = parseRange("bytes=-18446744073709551615", 10);
        ASSERT_EQ(r.kind, RangeResult::Kind::Partial);
        EXPECT_EQ(r.range.first, 0u);
        EXPECT_EQ(r.range.last, 9u);
    }
}

TEST(HttpParserRange, HandlesUnsatisfiableAndZeroSizeFiles) {
    EXPECT_EQ(parseRange("bytes=10-20", 10).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=10-", 10).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=-0", 10).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=18446744073709551615-", 10).kind, RangeResult::Kind::Unsatisfiable);

    EXPECT_EQ(parseRange("bytes=0-0", 0).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=0-", 0).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=-1", 0).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=-0", 0).kind, RangeResult::Kind::Unsatisfiable);
}

TEST(HttpParserRange, IgnoresInvalidSyntaxOtherUnitsMultipleRangesAndOverflow) {
    const std::vector<std::string> ignored = {
        "",
        "items=0-5",
        "kilobytes=0-1",
        "bytes=",
        "bytes=-",
        "bytes=5-3",
        "bytes=a-b",
        "bytes=0-1-2",
        "bytes=+0-1",
        "bytes= 0-1",
        "bytes=0-1, 2-3",
        "bytes=0-1,2-3",
    };

    for (const auto& val : ignored) {
        EXPECT_EQ(parseRange(val, 100).kind, RangeResult::Kind::None) << "val=" << val;
    }
    // Numbers too big for 64 bits are valid positions far past the end of the file.
    EXPECT_EQ(parseRange("bytes=18446744073709551616-", 100).kind, RangeResult::Kind::Unsatisfiable);
    EXPECT_EQ(parseRange("bytes=18446744073709551616-18446744073709551617", 100).kind,
              RangeResult::Kind::Unsatisfiable);
    const RangeResult clamped = parseRange("bytes=5-18446744073709551616", 100);
    EXPECT_EQ(clamped.kind, RangeResult::Kind::Partial);
    EXPECT_EQ(clamped.range.last, 99U);
    const RangeResult wholeFile = parseRange("bytes=-18446744073709551616", 100);
    EXPECT_EQ(wholeFile.kind, RangeResult::Kind::Partial);
    EXPECT_EQ(wholeFile.range.length(), 100U);
    EXPECT_EQ(parseRange("items=0-5", 0).kind, RangeResult::Kind::None);
    EXPECT_EQ(parseRange("bytes=0-1,2-3", 0).kind, RangeResult::Kind::None);
}

// --- Fuzz test ---

TEST(HttpParserFuzz, NeverCrashesOrThrowsOnMutatedInputs) {
    const std::vector<std::string> headSeeds = {
        "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "PUT /files/a.bin HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\nExpect: 100-continue\r\n\r\n",
        "OPTIONS * HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
        "GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n",
    };
    const std::vector<std::string> rangeSeeds = {
        "bytes=0-10",
        "bytes=5-",
        "bytes=-3",
        "bytes=0-1,2-3",
        "items=0-1",
    };
    constexpr std::string_view kInterestingChars =
        "\r\n\0 :/-019aAzZ*,;\t\x01\x7f";

    std::mt19937 rng(0x5EED1234u);
    std::uniform_int_distribution<std::size_t> opDist(0, 4);
    std::uniform_int_distribution<std::size_t> byteDist(0, 255);
    std::uniform_int_distribution<std::size_t> charDist(0, kInterestingChars.size() - 1);

    constexpr int kIterations = 20000;
    for (int i = 0; i < kIterations; ++i) {
        std::string head = headSeeds[static_cast<std::size_t>(i) % headSeeds.size()];
        const std::size_t mutations = 1 + (rng() % 4);
        for (std::size_t m = 0; m < mutations; ++m) {
            const std::size_t op = opDist(rng);
            if (op == 0 && !head.empty()) {
                // Delete byte
                head.erase(rng() % head.size(), 1);
            } else if (op == 1 && head.size() < 512) {
                // Insert interesting byte
                head.insert(rng() % (head.size() + 1), 1, kInterestingChars[charDist(rng)]);
            } else if (op == 2 && !head.empty()) {
                // Replace with arbitrary byte
                head[rng() % head.size()] = static_cast<char>(byteDist(rng));
            } else if (op == 3 && !head.empty()) {
                // Truncate
                head.resize(rng() % (head.size() + 1));
            } else if (!head.empty()) {
                // Flip a bit
                head[rng() % head.size()] ^= static_cast<char>(1u << (rng() % 8));
            }
        }

        const std::size_t from = head.empty() ? 0 : (rng() % (head.size() + 4));
        EXPECT_NO_THROW({
            (void)findHeadEnd(head, from);
            (void)parseRequestHead(head);
        });

        std::string range = rangeSeeds[static_cast<std::size_t>(i) % rangeSeeds.size()];
        if (!range.empty()) {
            const std::size_t pos = rng() % (range.size() + 1);
            if (rng() % 2 == 0) {
                range.insert(pos, 1, kInterestingChars[charDist(rng)]);
            } else if (!range.empty()) {
                range[rng() % range.size()] = static_cast<char>(byteDist(rng));
            }
        }
        const std::uint64_t size = (i % 5 == 0) ? 0ULL : static_cast<std::uint64_t>(rng());
        EXPECT_NO_THROW({ (void)parseRange(range, size); });
    }
}

}  // namespace
}  // namespace faststore

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace faststore {

struct Config {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080;  // 0 lets the kernel choose
    std::string root = "./data";
    std::size_t threads = 0;    // 0 means one per CPU core
    std::size_t maxConnections = 10000;
    std::size_t maxHeaderBytes = 16 * 1024;
    std::uint64_t maxUploadBytes = 16ULL * 1024 * 1024 * 1024;
    int idleTimeoutSeconds = 60;    // no progress for this long: close
    int headerTimeoutSeconds = 10;  // time to finish sending the headers
    bool useSendfile = true;
    bool accessLog = true;  // one line per request on stderr
    std::string corsOrigin;  // empty: no CORS headers
    std::string uiFile;      // HTML page served at "/"; empty: "/" is 404
    std::string token;       // from FASTSTORE_TOKEN; empty: PUT and DELETE always get 401
};

// Fills `config` from the command line. Throws std::invalid_argument with a message
// for the user. Returns false if --help was requested.
bool parseArgs(int argc, char** argv, Config& config);

std::string usage();

}  // namespace faststore

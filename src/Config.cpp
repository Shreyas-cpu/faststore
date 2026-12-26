#include "faststore/Config.hpp"

#include <arpa/inet.h>

#include <charconv>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace faststore {

namespace {

std::uint64_t parseBoundedUint(std::string_view flag, std::string_view val,
                               std::uint64_t minVal, std::uint64_t maxVal) {
    if (val.empty()) {
        throw std::invalid_argument(std::string(flag) + ": value must not be empty");
    }
    std::uint64_t parsed = 0;
    const char* begin = val.data();
    const char* end = begin + val.size();
    auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc{} || ptr != end) {
        throw std::invalid_argument(std::string(flag) + ": invalid integer '" +
                                    std::string(val) + "'");
    }
    if (parsed < minVal || parsed > maxVal) {
        throw std::invalid_argument(std::string(flag) + ": value " + std::string(val) +
                                    " out of range [" + std::to_string(minVal) + ", " +
                                    std::to_string(maxVal) + "]");
    }
    return parsed;
}

bool hasControlChars(std::string_view s) noexcept {
    for (char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool parseArgs(int argc, char** argv, Config& config) {
    if (const char* envToken = std::getenv("FASTSTORE_TOKEN")) {
        config.token = envToken;
    } else {
        config.token.clear();
    }

    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) {
            throw std::invalid_argument("null command-line argument");
        }
        const std::string_view arg(argv[i]);

        if (arg == "--help") {
            return false;
        }
        if (arg == "--no-sendfile") {
            config.useSendfile = false;
            continue;
        }
        if (arg == "--no-access-log") {
            config.accessLog = false;
            continue;
        }

        if (arg.size() < 3 || arg.substr(0, 2) != "--") {
            throw std::invalid_argument("unexpected argument: " + std::string(arg));
        }

        const std::size_t eq = arg.find('=');
        const std::string_view name = (eq == std::string_view::npos) ? arg : arg.substr(0, eq);

        if (name == "--help" || name == "--no-sendfile" || name == "--no-access-log") {
            throw std::invalid_argument(std::string(name) + " does not take a value");
        }

        auto takeValue = [&]() -> std::string_view {
            if (eq != std::string_view::npos) {
                return arg.substr(eq + 1);
            }
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                throw std::invalid_argument("missing value for " + std::string(name));
            }
            return std::string_view(argv[++i]);
        };

        const std::string_view val = takeValue();

        if (name == "--host") {
            std::string host(val);
            struct in_addr addr {};
            if (host.empty() || ::inet_pton(AF_INET, host.c_str(), &addr) != 1) {
                throw std::invalid_argument("--host: invalid IPv4 address '" + host + "'");
            }
            config.host = std::move(host);
        } else if (name == "--port") {
            config.port = static_cast<std::uint16_t>(parseBoundedUint(name, val, 0, 65535));
        } else if (name == "--root") {
            if (val.empty()) {
                throw std::invalid_argument("--root: path must not be empty");
            }
            config.root = std::string(val);
        } else if (name == "--threads") {
            config.threads = static_cast<std::size_t>(parseBoundedUint(name, val, 0, 256));
        } else if (name == "--max-connections") {
            config.maxConnections =
                static_cast<std::size_t>(parseBoundedUint(name, val, 1, 1000000));
        } else if (name == "--max-upload-bytes") {
            config.maxUploadBytes = parseBoundedUint(
                name, val, 1, std::numeric_limits<std::uint64_t>::max());
        } else if (name == "--idle-timeout") {
            config.idleTimeoutSeconds =
                static_cast<int>(parseBoundedUint(name, val, 1, 86400));
        } else if (name == "--header-timeout") {
            config.headerTimeoutSeconds =
                static_cast<int>(parseBoundedUint(name, val, 1, 3600));
        } else if (name == "--cors-origin") {
            if (val.empty() || hasControlChars(val)) {
                throw std::invalid_argument("--cors-origin: invalid origin");
            }
            config.corsOrigin = std::string(val);
        } else if (name == "--ui") {
            if (val.empty()) {
                throw std::invalid_argument("--ui: file path must not be empty");
            }
            config.uiFile = std::string(val);
        } else {
            throw std::invalid_argument("unknown option: " + std::string(name));
        }
    }

    return true;
}

std::string usage() {
    return
        "Usage: faststore [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  --host IPv4             Bind address (default: 127.0.0.1)\n"
        "  --port N                Listen port, 0 for kernel-chosen (default: 8080, 0..65535)\n"
        "  --root DIR              Storage directory (default: ./data)\n"
        "  --threads N             Worker threads, 0 for CPU count (default: 0, 0..256)\n"
        "  --max-connections N     Max open connections (default: 10000, 1..1000000)\n"
        "  --max-upload-bytes N    Max upload size in bytes (default: 17179869184)\n"
        "  --idle-timeout SEC      Idle connection timeout in seconds (default: 60, 1..86400)\n"
        "  --header-timeout SEC    Header read timeout in seconds (default: 10, 1..3600)\n"
        "  --cors-origin ORIGIN    Allowed CORS origin (default: disabled)\n"
        "  --ui FILE               HTML file served at '/' (default: disabled)\n"
        "  --no-sendfile           Disable sendfile() and copy through user space\n"
        "  --no-access-log         Do not log each request to stderr\n"
        "  --help                  Show this help message and exit\n"
        "\n"
        "Environment:\n"
        "  FASTSTORE_TOKEN         Bearer token required for PUT and DELETE\n";
}

}  // namespace faststore

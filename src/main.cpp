#include <signal.h>
#include <sys/resource.h>

#include <cerrno>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>

#include "faststore/Config.hpp"
#include "faststore/Connection.hpp"
#include "faststore/EventLoop.hpp"

namespace {

// SIGINT and SIGTERM are read through a signalfd, so every thread must block them.
// Threads inherit this mask, which is why it is set before any are created.
void setUpSignals() {
    struct sigaction ignore {};
    ignore.sa_handler = SIG_IGN;
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    // SIGPIPE would kill the whole server when one client disconnects mid-download,
    // SIGXFSZ when an upload passes a "ulimit -f". Ignored, both become normal errors.
    if (::sigaction(SIGPIPE, &ignore, nullptr) != 0 ||
        ::sigaction(SIGXFSZ, &ignore, nullptr) != 0 ||
        ::sigprocmask(SIG_BLOCK, &blocked, nullptr) != 0) {
        throw std::system_error(errno, std::generic_category(), "signals");
    }
}

// Each connection needs one descriptor, or two during a transfer. If the system allows
// fewer than that, accept fewer clients instead of failing the ones we already have.
void fitConnectionsToFileLimit(faststore::Config& config) {
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < limit.rlim_max) {
        limit.rlim_cur = limit.rlim_max;
        if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) {
            std::cerr << "warning: could not raise the open file limit\n";
        }
    }
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY) {
        return;
    }
    constexpr rlim_t reserved = 32;  // our own descriptors
    const rlim_t possible = limit.rlim_cur > reserved + 2 ? (limit.rlim_cur - reserved) / 2 : 1;
    if (config.maxConnections > possible) {
        std::cerr << "warning: open file limit " << limit.rlim_cur << " allows only " << possible
                  << " connections\n";
        config.maxConnections = static_cast<std::size_t>(possible);
    }
}

std::string readPage(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::string page{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (!file || page.empty()) {
        throw std::runtime_error("cannot read --ui file: " + path);
    }
    return page;
}

}  // namespace

int main(int argc, char** argv) {
    faststore::Config config;
    try {
        if (!faststore::parseArgs(argc, argv, config)) {
            std::cout << faststore::usage();
            return 0;
        }
    } catch (const std::invalid_argument& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 2;
    }

    try {
        setUpSignals();
        fitConnectionsToFileLimit(config);
        faststore::ServerContext context(config);
        if (!config.uiFile.empty()) {
            context.uiPage = readPage(config.uiFile);
        }
        if (config.token.empty()) {
            std::cerr << "warning: FASTSTORE_TOKEN is not set, so uploads and deletes are off\n";
        }
        faststore::EventLoop loop(context);
        std::cout << "faststore listening on " << config.host << ':' << loop.port() << std::endl;
        loop.run();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}

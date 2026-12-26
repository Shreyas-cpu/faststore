# FastStore

FastStore is an HTTP/1.1 file storage server for Linux written from scratch in C++17 using POSIX and Linux system calls (`epoll`, `sendfile`, `openat`, `renameat`, `fsync`). It is designed to store, list, stream, resume, and delete files—including multi-gigabyte transfers across many concurrent clients—with bounded memory and no external HTTP or networking dependencies.

> **Transparency note:** AI agents wrote this code, directed by Shreyas Mudholkar. [docs/INTERVIEW.md](docs/INTERVIEW.md) explains how it works.

![Uploading two files in the web page](docs/images/demo.gif)

The web page on a local server. The upload speed is limited to 14 MB/s so the progress is visible.

## Architecture

```mermaid
flowchart TD
    Clients["Clients (curl / browser / reverse proxy)"] --> Listen["Non-blocking listening socket"]
    Listen --> Epoll["Single-threaded epoll event loop"]
    Epoll -- "EPOLLONESHOT hand-off" --> Queue["Bounded job queue (mutex + condvar)"]
    Queue --> Workers["Fixed worker thread pool"]
    Workers -- "Parse HTTP/1.1 & state machine" --> Conn["Connection handler"]
    Conn -- "GET / HEAD (up to 1 MiB/turn)" --> Sendfile["sendfile() zero-copy path"]
    Conn -- "PUT (fixed buffer)" --> Temp["openat() hidden temp file -> fsync() -> renameat()"]
    Sendfile --> Disk["Storage directory (--root)"]
    Temp --> Disk
    Workers -- "Re-arm fd" --> Epoll
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for a detailed walkthrough of the event loop, `EPOLLONESHOT` hand-off, bounded queue back-pressure, `sendfile` chunking fairness, upload durability, timeouts, shutdown, and design trade-offs.

## Quick Start

### Prerequisites

- Linux kernel with `epoll` and `sendfile`
- CMake 3.16+, a C++17 compiler (GCC or Clang)
- GoogleTest and Python 3 (only required when building/running tests)

### Build and Run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

export FASTSTORE_TOKEN="$(openssl rand -hex 32)"
./build/faststore --port 8080 --root ./data --ui demo/index.html
```

When ready, the server prints `faststore listening on 127.0.0.1:8080` to stdout and logs one access line per request to stderr.

### CLI Options

```text
faststore [--host IPv4] [--port N] [--root DIR] [--threads N] [--max-connections N]
          [--max-upload-bytes N] [--idle-timeout SEC] [--header-timeout SEC]
          [--cors-origin ORIGIN] [--ui FILE] [--no-sendfile] [--no-access-log] [--help]
```

Both `--flag value` and `--flag=value` are accepted. `--port 0` lets the kernel pick an ephemeral port, and `--threads 0` (the default) creates one worker thread per CPU core.

### Basic Usage

```bash
# Upload a file (requires FASTSTORE_TOKEN)
curl -T report.tar.gz -H "Authorization: Bearer $FASTSTORE_TOKEN" http://127.0.0.1:8080/files/report.tar.gz

# List stored files
curl http://127.0.0.1:8080/files

# Download or resume an interrupted download
curl -C - -o report.tar.gz http://127.0.0.1:8080/files/report.tar.gz

# Delete a file (requires FASTSTORE_TOKEN)
curl -X DELETE -H "Authorization: Bearer $FASTSTORE_TOKEN" http://127.0.0.1:8080/files/report.tar.gz
```

## HTTP API

Every response includes `Content-Length` (except `204`), `Connection`, and `X-Content-Type-Options: nosniff`. Error responses return JSON (`{"error":"..."}`). See [docs/CONTRACT.md](docs/CONTRACT.md) for the complete specification.

| Method | Path | Auth | Description |
|---|---|---|---|
| `GET`, `HEAD` | `/health` | No | Liveness check (`200` `{"status":"ok"}`) |
| `GET`, `HEAD` | `/metrics` | No | Prometheus text metrics (connections, requests, bytes, uptime) |
| `GET`, `HEAD` | `/` | No | Serves `--ui` HTML page, or `404` if unset |
| `GET`, `HEAD` | `/files` | No | Sorted JSON array of `{"name":..., "size":...}` entries |
| `GET`, `HEAD` | `/files/{name}` | No | Download file (`ETag`, `Accept-Ranges: bytes`); supports `Range` (`206`/`416`) and `If-Range` |
| `PUT` | `/files/{name}` | Bearer | Upload raw body (`201` created, `204` replaced); supports `Expect: 100-continue` |
| `DELETE` | `/files/{name}` | Bearer | Delete file (`204` deleted, `404` missing) |
| `OPTIONS` | Any known path | No | `204` with `Allow` (and CORS headers when `--cors-origin` matches `Origin`) |

Supported status codes: `200`, `201`, `204`, `206`, `400`, `401`, `404`, `405`, `411`, `413`, `416`, `431`, `500`, `501`, `503`, `507`.

## How It Works

1. **Event loop**: One thread runs `epoll_wait` on non-blocking sockets, accepts connections up to `--max-connections`, and tracks header and idle timeouts.
2. **Worker hand-off**: Client sockets use `EPOLLONESHOT` so at most one worker thread from the bounded `ThreadPool` processes a connection at a time.
3. **Downloads**: Metadata is fetched from the opened file descriptor (`ETag` from inode, size, and nanosecond mtime). `sendfile()` transfers up to 1 MiB per turn before re-arming `EPOLLOUT`, preventing large downloads from starving other clients. (`--no-sendfile` switches to a user-space read/write loop for comparison.)
4. **Uploads**: Request bodies stream through a fixed-size buffer into a hidden temporary file inside `--root`. On completion, `fsync()` + `renameat()` + directory `fsync()` make the file atomically visible; aborted uploads remove their temporary file.

## Security Notes

- **Localhost by default**: Binds to `127.0.0.1` unless `--host` is overridden. Terminate TLS in a reverse proxy such as Nginx (see [deploy/README.md](deploy/README.md)).
- **Bearer authentication**: `PUT` and `DELETE` require `Authorization: Bearer <token>` matching `FASTSTORE_TOKEN`. If unset, all mutating requests return `401`.
- **Path-traversal and symlink defense**: File names are restricted to 1–255 characters of `[A-Za-z0-9._-]` and cannot start with `.` (blocking `.`, `..`, and slashes). Storage operations use `openat()` with `O_NOFOLLOW` relative to the root directory descriptor (`0700`) and non-blocking checks against special files such as FIFOs.
- **Strict HTTP/1.1 parser**: Rejects bare CR/LF, control characters, folded headers, invalid header names, missing/duplicate `Host` in HTTP/1.1, conflicting `Content-Length`/`Transfer-Encoding`, and chunked uploads (`501`).
- **Resource bounds & signals**: Enforces header size (`16 KiB`, max 100 headers), upload size, connection count, and timeouts; ignores `SIGPIPE` so abrupt client disconnects cannot terminate the process.

## Testing

Run the GoogleTest unit suite and Python integration tests with CTest:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

To run with sanitizers (AddressSanitizer + UndefinedBehaviorSanitizer, or ThreadSanitizer in a separate build directory):

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DFASTSTORE_SANITIZE="address;undefined"
cmake --build build-asan --parallel
ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DFASTSTORE_SANITIZE=thread
cmake --build build-tsan --parallel
ctest --test-dir build-tsan --output-on-failure
```

## Limits and Scope

| Setting / Limit | Default | Notes |
|---|---|---|
| `--max-connections` | `10000` | New connections past the limit receive best-effort `503` and close |
| Header block size | `16 KiB` | Exceeding returns `431`; more than 100 headers also returns `431` |
| `--max-upload-bytes` | `16 GiB` | Requires `Content-Length` (`411` if missing, `413` if exceeded) |
| `--idle-timeout` | `60 s` | Connections with no forward progress are closed without a reply |
| `--header-timeout` | `10 s` | Slow header sends are closed without a reply |
| File names | `1–255` bytes | Letters, digits, `.`, `_`, `-` only; cannot start with `.` |

**Known limits:** `fsync()` runs on a worker thread, so if as many large uploads finish at the same moment as there are workers, other requests wait for the disk. There is no limit per client address and no minimum transfer rate; put Nginx in front for that.

**Out of scope:** `Transfer-Encoding: chunked` uploads (`501`), multi-part byte ranges (ignored, returning `200` full file), built-in TLS, HTTP/2, user accounts, databases, replication, and non-Linux platforms.

## Project Layout

```text
CMakeLists.txt          Build configuration and sanitizer/test targets
LICENSE                 MIT License
README.md               Project overview
include/faststore/      Public C++17 headers (Config, FileStore, HttpParser, ThreadPool, UniqueFd)
src/                    Core server implementation and main entry point
tests/                  GoogleTest unit tests and Python integration tests
bench/                  Benchmark scripts and recorded results
demo/                   Optional browser UI (--ui)
deploy/                 Dockerfile, hardened systemd unit, Nginx proxy config, deployment guide
docs/                   Behavioral contract (CONTRACT.md) and architecture notes (ARCHITECTURE.md)
```

## Benchmarks

Recorded benchmark runs and environment details live in [bench/RESULTS.md](bench/RESULTS.md).

## License

Licensed under the [MIT License](LICENSE).

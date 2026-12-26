# FastStore

A file server for Linux, written from scratch in C++17 with POSIX system calls. It stores, sends and deletes files over HTTP/1.1, handles many clients at once, and needs about 6 MB of memory even for a 5 GB transfer. The server uses no HTTP library and no framework.

![Uploading two files in the web page](docs/images/demo.gif)

*The included web page on a local server. The upload speed is limited to 14 MB/s so the progress is visible.*

> **How it was made:** AI agents wrote this code, directed by Shreyas Mudholkar. [docs/INTERVIEW.md](docs/INTERVIEW.md) explains how it works.

## Project in Numbers

| | Measured |
|---|---|
| Small files | **432,628 requests/s** with 1,000 connections, p99 latency 3.6 ms |
| Large files | **3.5 GB/s** for a 1 GB file in memory |
| Effect of `sendfile()` | **2.0x** the throughput with about a quarter of the CPU time |
| Open connections | **10,000** at once, all answered, about **0.9 KB** of server memory each |
| Memory | under **7 MiB** in every speed test, 5 GB downloads included |
| Test coverage | **90.7%** of lines, **98.5%** of functions |
| Tests | 37 unit tests, 12 regression checks and an integration suite, on 4 builds for every push |
| Size | about 2,200 lines of C++, a 203 KB program that needs only the standard C and C++ libraries |

The speeds are from one laptop in power-saver mode, with client and server on the same machine. A real network is slower. The memory per connection leaves out the kernel's own socket buffers.

## Architecture

![Architecture: clients talk to the event loop, which passes ready sockets through a bounded queue to the worker threads. Workers store uploads with a temp file, fsync and rename, and send downloads with sendfile.](docs/images/architecture.svg)

**In short:** one thread watches all connections and never touches files. When a client sends something, that connection becomes a job for one of the workers. The worker does a limited amount of work, then hands the connection back.

### States of a connection

<img src="docs/images/connection-states.png" alt="States of a connection, from reading headers to sending the response" width="560">

A network read or write often handles only part of the data. Each connection remembers how far it got and continues at the next event, so a slow client never holds a thread.

### How an upload stays safe

<img src="docs/images/upload.png" alt="Steps of an upload: check, write to a temp file, fsync, rename, reply 201" width="560">

Other clients see either the old file or the complete new one, never half a file. If the connection breaks, the temp file is deleted.

### Design decisions

| Decision | Reason |
|---|---|
| `epoll` with a fixed thread pool | Thousands of idle connections cost almost nothing |
| `EPOLLONESHOT` | Only one worker handles a connection at a time |
| Bounded queue | Under heavy load the server slows down instead of filling the memory |
| `sendfile()` | The kernel sends the file without copying it through the program |
| At most 1 MiB per turn | A large download can't block small requests |
| Temp file, `fsync()`, `rename()` | A crash never leaves a broken file under its final name |

More detail: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Exact behaviour: [docs/CONTRACT.md](docs/CONTRACT.md).

## Benchmarks

Median of 5 runs against Nginx on the same laptop (Core Ultra 7 155H, power-saver profile, client and server on localhost).

| Test | FastStore | Nginx |
|---|---|---|
| 1 GB download from memory | 3,511 MB/s | 4,138 MB/s |
| 1 GB download without `sendfile()` | 1,775 MB/s | not tested |
| 5 GB download from disk | 1,918 MB/s | 2,534 MB/s |
| 1 KB files, 100 connections | 357,027 req/s | 606,844 req/s |
| 1 KB files, 1,000 connections | 432,628 req/s | 691,966 req/s |
| p99 latency, 100 connections | 0.44 ms | 2.28 ms |
| p99 latency, 1,000 connections | 3.60 ms | 5.90 ms |

Nginx has the higher throughput in every test; FastStore has the lower p99 latency, at a lower request rate. [bench/RESULTS.md](bench/RESULTS.md) has the commands, all raw values and the likely reasons.

## Quick Start

You need Linux, CMake 3.16 or newer, and GCC or Clang. The tests also need GoogleTest and Python 3.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

export FASTSTORE_TOKEN="$(openssl rand -hex 16)"
./build/faststore --port 8080 --root ./data --ui demo/index.html
```

Open http://127.0.0.1:8080. Uploading and deleting need the token.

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

### CLI Options

```text
faststore [--host IPv4] [--port N] [--root DIR] [--threads N] [--max-connections N]
          [--max-upload-bytes N] [--idle-timeout SEC] [--header-timeout SEC]
          [--cors-origin ORIGIN] [--ui FILE] [--no-sendfile] [--no-access-log] [--help]
```

Both `--flag value` and `--flag=value` are accepted. `--port 0` lets the kernel pick an ephemeral port, and `--threads 0` (the default) creates one worker thread per CPU core.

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

## Security Notes

- **Localhost by default**: Binds to `127.0.0.1` unless `--host` is overridden. Terminate TLS in a reverse proxy such as Nginx (see [deploy/README.md](deploy/README.md)).
- **Bearer authentication**: `PUT` and `DELETE` require `Authorization: Bearer <token>` matching `FASTSTORE_TOKEN`. If unset, all mutating requests return `401`.
- **Path-traversal and symlink defense**: File names are restricted to 1–255 characters of `[A-Za-z0-9._-]` and cannot start with `.` (blocking `.`, `..`, and slashes). Storage operations use `openat()` with `O_NOFOLLOW` relative to the root directory descriptor (`0700`) and non-blocking checks against special files such as FIFOs.
- **Strict HTTP/1.1 parser**: Rejects bare CR/LF, control characters, folded headers, invalid header names, missing/duplicate `Host` in HTTP/1.1, conflicting `Content-Length`/`Transfer-Encoding`, and chunked uploads (`501`).
- **Resource bounds & signals**: Enforces header size (`16 KiB`, max 100 headers), upload size, connection count, and timeouts; ignores `SIGPIPE` so abrupt client disconnects cannot terminate the process.

## Testing

```bash
ctest --test-dir build --output-on-failure            # unit, integration and regression tests
python3 tests/acceptance.py build/faststore .         # large files; needs about 13 GB of free disk space
```

Every push is tested on GitHub with GCC, Clang, AddressSanitizer + UndefinedBehaviorSanitizer, and ThreadSanitizer. To use a sanitizer yourself:

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DFASTSTORE_SANITIZE=thread
cmake --build build-tsan -j && ctest --test-dir build-tsan --output-on-failure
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
include/faststore/   Headers, one per part
src/
  main.cpp           Start-up, signals, file limits
  EventLoop.cpp      epoll, accepting clients, timeouts, shutdown
  ThreadPool.cpp     Workers and the bounded queue
  Connection.cpp     State machine, requests, downloads and uploads
  HttpParser.cpp     Strict request and Range parsing
  FileStore.cpp      Safe file access, temp files, listing
  AccessLog.cpp      Logging that can't block the workers
  Config.cpp         Command line
tests/               Unit, integration, regression and large-file tests
bench/               Benchmark script and results
demo/                Web page
deploy/              Docker, systemd and Nginx examples
docs/                Architecture, exact behaviour, interview guide
```

## License

[MIT](LICENSE)

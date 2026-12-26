# FastStore: high-speed file server in C++

Read this file before every task. `FastStore` is a working name.

## What we are building

A file storage server for Linux, written from scratch in C++17 with POSIX system calls. It stores, serves and deletes files over HTTP/1.1. It must handle very large files and many clients at once without using much memory.

HTTP is used so browsers and `curl` can talk to it directly. Later it can become the backend for NoteSphere, a notes-sharing site.

## Why it exists

Shreyas is a final-year Computer Science student applying for software roles at companies like Qualcomm. This project must prove, with code he can explain:

- C/C++ and memory management
- Threads, mutexes and condition variables
- TCP sockets and non-blocking I/O
- Linux system calls and performance measurement

Clear code and honest benchmark numbers matter more than extra features.

## How to work with Shreyas

He has to defend every line in interviews, so act as a mentor first.

- **He writes the core:** `EventLoop`, `ThreadPool`, `Connection` and the file transfer code. Explain the idea, give hints and review his code. Write these parts only if he clearly asks.
- **You may write:** CMake files, tests, benchmark scripts, CI and README drafts.
- Work on one milestone at a time. Don't start the next until the current checks pass.
- Before each core part, explain in plain English what it does, why it is needed and what can go wrong.
- After each milestone, ask him 3 interview-style questions about it.
- Never invent a benchmark number. Record only results from real runs.
- If a request conflicts with this file, point it out and ask.

## Tech rules

- C++17, GCC or Clang, CMake, Linux only
- Standard library and POSIX/Linux calls only in the server
- GoogleTest is allowed for tests
- No Boost, no HTTP library and no web framework
- Compile with `-Wall -Wextra -Wpedantic -Werror`
- Wrap every file descriptor in an RAII class, so it always closes
- No raw `new` or `delete`
- Check the result of every system call, including `EINTR` and `EAGAIN`

## Architecture

```
Clients
   |
   v
Listening socket (non-blocking)
   |
   v
Event loop: one thread, epoll
   |  puts ready connections in a queue
   v
Bounded job queue (mutex + condition variable)
   |
   v
Worker threads (one per CPU core by default)
   |-- parse HTTP request
   |-- download: sendfile(), file to socket
   |-- upload: fixed buffer, socket to temp file, then rename
   v
Storage folder on disk
```

### Key design decisions

| Decision | Reason |
|---|---|
| `epoll` with non-blocking sockets | Thousands of open connections without a thread for each |
| `EPOLLONESHOT` | Only one worker handles a connection at a time |
| Fixed thread pool | Limits CPU and memory use under load |
| `sendfile()` for downloads | The kernel sends file data without copying it through our program |
| Fixed-size buffers for uploads | A 10 GB upload uses the same memory as a 10 MB one |
| Up to 1 MiB sent per turn, then re-arm | One huge download can't block other clients |
| Temp file, `fsync()`, then `rename()` | Nobody sees a half-uploaded file |

### Connection states

`READING_HEADERS -> READING_BODY or SENDING_RESPONSE -> KEEP_ALIVE or CLOSED`

A partial read or write is normal. Save the progress, wait for the next `epoll` event, then continue.

## API

| Method | Path | Result |
|---|---|---|
| GET | `/health` | 200 if the server is running |
| GET | `/files` | JSON list of names and sizes |
| GET | `/files/{name}` | Download; supports one `Range`, so transfers can resume |
| HEAD | `/files/{name}` | Size and headers only |
| PUT | `/files/{name}` | Upload the raw file as the request body |
| DELETE | `/files/{name}` | Delete the file |

Status codes to support: 200, 201, 204, 206, 400, 401, 404, 405, 411, 413, 416, 431, 500, 501, 503, 507.

### HTTP details that are easy to miss

- `curl` may send `Expect: 100-continue` before a large upload. Reply `100 Continue`, or it will pause.
- Uploads must have `Content-Length`. Return 411 if it is missing.
- Chunked uploads are out of scope. Return 501.
- Reject a request that has both `Content-Length` and `Transfer-Encoding`.
- Browser clients need CORS headers and `OPTIONS` replies. Allow only the configured origin.

## Security rules

- Listen on `127.0.0.1` by default.
- PUT and DELETE need a bearer token, read from the `FASTSTORE_TOKEN` environment variable. Never commit it.
- Allow file names with letters, digits, `.`, `_` and `-` only. Reject `.`, `..`, slashes and names that start with a dot.
- Open files relative to the storage folder with `openat()` and `O_NOFOLLOW`.
- Limit header size, upload size, open connections and idle time.
- Ignore `SIGPIPE`, so a client that disconnects can't kill the server.
- Do not write TLS code. Use Nginx or Caddy in front for HTTPS.

## Folder layout

```
CMakeLists.txt
CLAUDE.md
README.md
.gitignore
include/faststore/
src/
  main.cpp
  EventLoop.cpp
  ThreadPool.cpp
  Connection.cpp
  HttpParser.cpp
  FileStore.cpp
tests/
bench/
  run.sh
  RESULTS.md
```

Keep `build/`, stored files and `.env` out of Git.

## Milestones

### 1. Blocking server
One client at a time, with GET and PUT.
- [ ] Upload and download a 1 GB file; `sha256sum` matches

### 2. Thread pool
Bounded queue, worker threads and clean shutdown.
- [ ] 50 clients at once, all checksums match
- [ ] ThreadSanitizer reports no data races

### 3. Event loop
Non-blocking sockets, `epoll` and connection states.
- [ ] 1,000 idle connections stay open while a download still works
- [ ] Slow clients don't block fast ones

### 4. Fast transfers
`sendfile()`, `Range` support and a `--no-sendfile` option for comparison.
- [ ] An interrupted download resumes with `curl -C -`
- [ ] Memory stays roughly flat during a 5 GB upload and download

**The project can go on a resume after milestone 4, once the benchmarks are recorded.**

### 5. Safety and tests
Limits, timeouts, token check and GitHub Actions.
- [ ] Unit tests for the parser, file names and ranges
- [ ] AddressSanitizer and UndefinedBehaviorSanitizer runs are clean
- [ ] Path traversal and oversized requests are rejected

### 6. Demo
A small web page with upload progress, or the NoteSphere frontend.
- [ ] README has a diagram, a demo GIF and benchmark results

### Optional, only after milestone 6
- `splice()` for uploads
- One event loop per core with `SO_REUSEPORT`
- `io_uring` version, compared with `epoll`

## Build and test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

export FASTSTORE_TOKEN="$(openssl rand -hex 16)"
./build/faststore --port 8080 --root ./data --threads 8
```

```bash
fallocate -l 1G big.bin
curl -T big.bin -H "Authorization: Bearer $FASTSTORE_TOKEN" http://127.0.0.1:8080/files/big.bin
curl -o copy.bin http://127.0.0.1:8080/files/big.bin
sha256sum big.bin copy.bin
```

Use separate Debug builds for AddressSanitizer and ThreadSanitizer. They can't run together.

## Benchmarks

Test the Release build and record results in `bench/RESULTS.md`.

| Test | Tool | Record |
|---|---|---|
| One 5 GB download | `curl` | MB/s |
| Same download with `--no-sendfile` | `curl` | MB/s and CPU use |
| 1 KB files, 100 and 1,000 connections | `wrk` | Requests/s and p99 latency |
| Memory during a 5 GB transfer | `/usr/bin/time -v` | Peak memory |
| Same tests on Nginx | `curl`, `wrk` | For comparison |

Rules for honest numbers:
- Run each test 5 times and use the median.
- Write down the CPU, RAM, disk, kernel version and exact command.
- Say whether the test used localhost or a real network. Localhost speeds are much higher.
- Say whether the file was already in memory (page cache) or read from disk.
- Being slower than Nginx is fine. Explain why.

## Out of scope

User accounts, a database, HTTP/2, TLS, file encryption, replication across servers, and Windows support.

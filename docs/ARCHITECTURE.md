# FastStore Architecture

FastStore is a single-process, multi-threaded HTTP/1.1 file server for Linux. Its design keeps memory usage bounded and avoids blocking any client on slow peers or large disk/network transfers.

## Request Lifecycle

Each TCP connection moves through a small state machine:

```text
READING_HEADERS ──▶ READING_BODY (PUT)     ──▶ KEEP_ALIVE or CLOSED
                └──▶ SENDING_RESPONSE       ──▶ KEEP_ALIVE or CLOSED
```

All file descriptors (listening socket, client sockets, `epoll` instance, storage directory, and open files) are wrapped in `UniqueFd` so descriptors are closed exactly once on scope exit without retrying `close()` on `EINTR`. `SIGPIPE` is ignored at startup so a client disconnecting mid-transfer yields `EPIPE` on `write()`/`sendfile()` rather than killing the process.

## Event Loop

A single thread runs the `epoll` event loop:

1. The listening socket is non-blocking. When `epoll_wait` reports it readable, the loop accepts pending connections until `EAGAIN`/`EWOULDBLOCK` and sets accepted client sockets to non-blocking mode.
2. If active connections have reached `--max-connections`, the server sends a best-effort `503` response and closes the accepted socket immediately.
3. Accepted client sockets are registered in `epoll` with `EPOLLONESHOT` and enter `READING_HEADERS`.
4. Between `epoll_wait` cycles, the event loop scans connection deadlines to close slow-header and idle connections.

Keeping `accept` and `epoll_wait` on one thread avoids lock contention on the connection table and makes timeout tracking straightforward.

## `EPOLLONESHOT` Hand-off

When `epoll` fires for a client socket under `EPOLLONESHOT`, the kernel automatically disables further readiness events for that socket until it is explicitly re-armed with `EPOLL_CTL_MOD`.

FastStore uses this to hand ownership cleanly to a worker thread:

1. The event loop sees a ready socket and pushes a job for that connection into the `ThreadPool`.
2. Because `EPOLLONESHOT` suppressed further events, the event loop will not wake up again for that socket while a worker is reading from it, parsing headers, writing to disk, or calling `sendfile()`.
3. At most one worker job exists per `Connection`, so workers never compete for one. The connection still has a mutex, for one reason: the timeout sweep on the loop thread may look at a connection while a worker is using it. The sweep only uses `try_lock`; if a worker holds the lock, the connection is busy and therefore not idle.
4. When the worker finishes its turn—either because a request completed (`KEEP_ALIVE`), the socket returned `EAGAIN` on a partial read/write, or a download yielded after its 1 MiB slice—it updates the connection's wanted events (`EPOLLIN` or `EPOLLOUT`) and re-arms the socket in `epoll` (or marks it `CLOSED` for cleanup).

## Bounded Pool and Back-pressure

`ThreadPool` creates a fixed number of worker threads (one per CPU core by default via `--threads 0`) fed by a bounded `std::queue` guarded by one `std::mutex` and two `std::condition_variable`s (`notEmpty_` and `notFull_`).

- **Bounded memory**: If disk I/O or CPU work slows down and the queue reaches capacity, `ThreadPool::submit()` blocks on `notFull_` rather than growing the queue indefinitely.
- **Back-pressure**: While `submit()` waits, the event loop pauses accepting new work, letting kernel TCP listen/receive buffers push back on clients naturally instead of exhausting process memory.
- **No recursive submission**: Jobs must never call `submit()` themselves; if the queue were full and every worker blocked in `submit()`, no thread would remain to drain the queue.

## `sendfile` Fairness

For `GET /files/{name}` (when `--no-sendfile` is not set), FastStore uses the Linux `sendfile()` system call to copy bytes directly from the open file descriptor to the client socket inside the kernel, avoiding user-space buffer copies.

Because `sendfile()` on a fast local disk or loopback interface can transfer gigabytes without returning `EAGAIN`, sending an entire large file in one worker turn would tie up that worker thread and starve shorter requests. To prevent this:

- Each worker turn caps `sendfile()` at **1 MiB** (respecting any active `Range` / `ByteRange` bounds).
- If bytes remain after sending up to 1 MiB (or on `EAGAIN`), the connection saves its current file offset and re-arms `EPOLLOUT` with `EPOLLONESHOT`, returning the worker thread to the pool.
- When `--no-sendfile` is passed, the worker reads and writes using a fixed-size user-space buffer with the same per-turn cap so benchmarks can isolate the effect of `sendfile()`.

## Upload Durability

`PUT /files/{name}` streams the request body using a fixed-size buffer so a multi-gigabyte upload consumes the same memory as a small one:

1. **Pre-flight checks**: Authentication (`401`), file name validation (`400`), `Content-Length` presence (`411`), `--max-upload-bytes` (`413`), and available filesystem space via `FileStore::beginUpload` (`ENOSPC` -> `507`) run before accepting the body. Only if all pass does FastStore send `100 Continue` for `Expect: 100-continue`.
2. **Path safety**: `FileStore` holds a directory descriptor to `--root` (created with mode `0700`) and performs all operations with `openat()` and `O_NOFOLLOW`, rejecting symlinks, directories, and non-regular files such as FIFOs (`O_NONBLOCK` prevents opening a FIFO from blocking a worker).
3. **Atomic commit**: `Upload::write` writes chunks to a hidden temporary file in the same directory (handling `EINTR` and short writes). On completion, `Upload::commit` calls `fsync()` on the file, `renameat()` to the target name, and `fsync()` on the directory so the new file is durable and never observed half-written.
4. **Cleanup**: If the connection drops or `Upload` is destroyed before `commit()`, its destructor unlinks the temporary file. On startup, `FileStore` removes any leftover hidden temporary files from an earlier crash.

## Timeouts

Two independent deadlines protect the server from stalled or abusive clients:

- **Header timeout (`--header-timeout`, default 10 s)**: Limits how long a client has to complete a request's header block (`\r\n\r\n`), mitigating slow-header attacks.
- **Idle timeout (`--idle-timeout`, default 60 s)**: Resets whenever a connection makes forward I/O progress; connections that sit idle or stop reading/writing are closed without sending a response.

In addition, header blocks larger than `16 KiB` or containing more than `100` headers are rejected with `431`, and the parser strictly rejects malformed lines, control characters, folded headers, and ambiguous `Content-Length` / `Transfer-Encoding` combinations (`400` or `501`).

## Clean Shutdown

On `SIGINT` or `SIGTERM`:

1. Both signals are blocked in every thread and read through a `signalfd`, so they arrive as ordinary epoll events. No code runs inside a signal handler.
2. The loop closes the listening socket and all idle connections. Requests in progress get up to 5 seconds to finish, and their responses say `Connection: close`. A second signal skips the wait.
3. `ThreadPool::shutdown()` marks `stopping_ = true`, wakes all waiting workers, runs the jobs already queued and joins every thread. The process exits with status `0`.

## Trade-offs Against Alternatives

| Choice in FastStore | Alternative | Trade-off |
|---|---|---|
| Single `epoll` loop + `ThreadPool` | Thread per connection | Avoids per-connection stack memory and context-switch overhead with thousands of idle keep-alive sockets, at the cost of explicit state management. |
| Single `epoll` loop | One `epoll` loop per core (`SO_REUSEPORT`) | Simpler connection accounting, timeout sweeps, and shutdown; can become a bottleneck only under extreme connection churn where `accept()`/`epoll_ctl()` saturates one core. |
| `epoll` + `sendfile()` | `io_uring` | Works across older Linux kernels and default container `seccomp` filters that block `io_uring` syscalls, though `epoll` requires more syscalls per small request and lacks async buffered disk writes. |
| Hidden temp file + `fsync` + `renameat` | Writing in place or `O_SYNC` per chunk | Preserves atomic visibility and crash durability without paying an `fsync` latency penalty on every buffer write. |
| Plain HTTP/1.1 behind Nginx/Caddy | Built-in TLS (OpenSSL) | Keeps the server dependency-free and allows kernel `sendfile()` over localhost TCP; requires a reverse proxy for public HTTPS traffic. |

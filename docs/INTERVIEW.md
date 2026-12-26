# Learning and defending FastStore

A study guide for Shreyas. It describes the code as it is, by function name. If this guide and the
code disagree, trust the code.

## 1. Read this first: who wrote it

AI agents wrote this code. Shreyas did not. The original plan in `CLAUDE.md` was that he would write
the core himself, and that is not what happened.

Say so openly in an interview, before anyone asks:

> "AI agents wrote the code for this project. I set the goal, then studied it, broke it on purpose
> and measured it. Ask me about any part of it."

Only say the parts that are true on the day. "Studied it and broke it" becomes true by doing section 5.

Why this is the best option:

- A few follow-up questions show who understands a program. Hiding the origin risks the whole interview.
- Reading, testing and fixing code that someone else wrote is most of a software job.
- "I don't know, but here is how I would find out" is a good answer. A guess stated as fact is not.

**Learn it by changing it.** Reading feels like understanding, but it isn't. Predict what a change will
do, make the change, then compare. A good next step is to rewrite `ThreadPool` from an empty file until
`tests/ThreadPoolTest.cpp` passes. After that, you can truthfully say you have written one.

## 2. Reading order

Read small pieces before big ones. For each file, close it afterwards and explain it out loud.

| # | File | What to look for |
|---|---|---|
| 1 | `docs/CONTRACT.md` | What the server promises. The code makes sense only against this |
| 2 | `include/faststore/UniqueFd.hpp` | Destructor closes. Copy is deleted, move leaves -1 behind. Why is `close()` never retried? |
| 3 | `ThreadPool.hpp`, `ThreadPool.cpp` | One mutex, two condition variables, predicates in `wait`, and the job running outside the lock |
| 4 | `HttpParser.hpp`, `HttpParser.cpp` | No I/O at all, so it is easy to test. See `findHeadEnd`, the strict checks, and `parseRange` |
| 5 | `FileStore.hpp`, `FileStore.cpp` | `openat` and `O_NOFOLLOW`. `Upload` as an RAII type. The order of steps in `Upload::commit` |
| 6 | `Connection.hpp` | The `State`, `Action` and `Io` enums. Which members hold progress between events? |
| 7 | `Connection.cpp` | Start at `onReady`. Then follow `stepHeaders`, `stepBody`, `stepSend` and `stepLinger` |
| 8 | `EventLoop.hpp`, `EventLoop.cpp` | The "who owns what" comment. Then `run`, `acceptClients`, `dispatch`, `serve`, `sweep` |
| 9 | `AccessLog.hpp`, `AccessLog.cpp` | A second producer and consumer, which drops lines instead of waiting. Why is the thread detached? |
| 10 | `Config.cpp`, `main.cpp` | Signals are set up before any thread exists. File limits. Exit codes 0, 1 and 2 |
| 11 | `tests/` | `ThreadPoolTest.cpp` first, then `regression_test.py`, where each test describes one past or possible bug |

### Which lock protects what

Learn this table by heart. It is the most likely follow-up to any threading question.

| Data | Protected by |
|---|---|
| `ThreadPool::queue_`, `stopping_` | `ThreadPool::mutex_` |
| Everything inside one `Connection` | `Connection::mutex()` |
| `EventLoop::closedIds_` | `closedMutex_` |
| `EventLoop::connections_` | No lock: only the loop thread touches it |
| `Metrics`, `draining`, `listingBytes`, `nextTemp_` | They are atomics |
| `Config`, `uiPage` | No lock: not changed after start-up |
| Waiting log lines | The mutex in `AccessLog::Shared` |

## 3. The life of a request

### One download: `GET /files/a.bin`

**Loop thread**

1. `EventLoop::run` waits in `epoll_wait`. The listening socket becomes readable.
2. `acceptClients` calls `accept4` with `SOCK_NONBLOCK | SOCK_CLOEXEC`, and wraps the result in a `UniqueFd`.
3. It creates a `Connection` in a `shared_ptr`, stores it in `connections_` under a new id, and adds the
   socket to epoll with `EPOLLIN | EPOLLONESHOT`.
4. Request bytes arrive. `epoll_wait` returns that id, and the kernel disarms the socket.
5. `dispatch` finds the connection and calls `ThreadPool::submit`. The job holds a copy of the `shared_ptr`.

**Worker thread**

6. `ThreadPool::workerLoop` takes the job. The job locks the connection's mutex and calls `serve`,
   which calls `Connection::onReady`.
7. `stepHeaders` reads with `recv` into a 64 KiB stack buffer and appends to `in_`. `findHeadEnd` looks for
   the blank line. If it isn't there yet and `recv` gives `EAGAIN`, the answer is `Action::WantRead`.
8. `parseRequestHead` checks the headers. `handleRequest` picks the route, then `handleFile` calls `sendFile`.
9. `FileStore::open` checks the name, then calls `openat` and `fstat`. Size and ETag come from that open file.
10. `parseRange` handles a `Range` header. `startResponse` builds the response headers in `out_`.
11. `stepSend` calls `flushOutput`, which uses `send` for the headers, then `transferFile`, which calls `sendfile`.
12. One of three things happens:
    - **`EAGAIN`:** the socket buffer is full. `Io::Blocked` becomes `Action::WantWrite`.
    - **1 MiB sent (`kTurnBudget`):** `Io::BudgetSpent` also becomes `Action::WantWrite`.
    - **All sent:** `requestDone` logs the request. The connection returns to `ReadingHeaders`, or closes.
13. For the first two, `serve` re-arms the socket with `epoll_ctl(EPOLL_CTL_MOD)` and `EPOLLOUT | EPOLLONESHOT`.
    `fileOffset_` and `fileRemaining_` remember the position. The next event goes back to step 4.

If the client disappears, `sendfile` fails and `serve` calls `Connection::close`. Then `reportClosed` writes to
an `eventfd`, and the loop thread removes the map entry in `collectClosed`.

### One upload: `PUT /files/a.bin`

Steps 1 to 8 are the same, up to `handleFile`.

1. `authorized` checks the bearer token. No match gives 401.
2. `startUpload` checks the name, `Content-Length`, `Content-Range` and the size limit, in that order.
3. `FileStore::beginUpload` checks free space with `fstatvfs`. It also refuses a name that belongs to a folder
   or another non-regular file. Then it creates `.tmp-N` with `openat` and `O_CREAT | O_EXCL | O_NOFOLLOW`.
4. If the client sent `Expect: 100-continue`, the state becomes `SendingContinue`, and `stepSend` sends
   `100 Continue`. This is skipped if body bytes are already in `in_`, or for HTTP/1.0.
5. `stepBody` first uses body bytes that arrived with the headers. Then it loops over `recv` with one 64 KiB
   buffer. It never asks for more than `bodyRemaining_`, because later bytes belong to the next request.
6. `storeBody` passes each piece to `Upload::write`, which loops over `write` until every byte is stored. After
   each 8 MiB it calls `sync_file_range`, a hint to start writing to disk early.
7. `EAGAIN` or an empty budget gives `Action::WantRead`. The worker is then free for other clients.
8. At zero bytes left, `finishUpload` calls `Upload::commit`: `fsync` on the file, `renameat2` with
   `RENAME_NOREPLACE`, then `fsync` on the folder. If the name is taken, it uses plain `renameat`.
9. The reply is 201 for a new file, or 204 for a replaced one.

If the client disappears during step 5, `recv` returns 0 or an error and `Connection::close` runs. It assigns an
empty `Upload{}`, so `Upload::discard` calls `unlinkat` on the temp file.

## 4. The six milestones

The repository holds the finished server, not one version per milestone. So there is no blocking server to show.
Be ready to explain what each step added.

The answers below are models. Say them in your own words, with the file open the first few times.

### Milestone 1: Blocking server

**Core idea.** A TCP connection is a stream of bytes, with no message boundaries. HTTP adds them: headers end at a
blank line, and `Content-Length` gives the body size. The simplest server accepts one client, reads, replies and
repeats, so one slow client blocks everybody. What survives from this step is safe ownership of descriptors,
correct loops around `read` and `write`, and safe file storage.

**Q1. What is RAII, and where does this project use it?**

RAII ties a resource to the lifetime of an object: the destructor releases it. `UniqueFd` does this for file
descriptors, so an early `return` or an exception can't leak one. Copying is deleted, because two owners would
close the same number twice. That is dangerous, since the kernel may already have given the number to another
file. Moving uses `std::exchange` to leave -1 in the source object. The same idea appears in `Upload`, whose
destructor deletes an unfinished temp file, and in `std::lock_guard`. `UniqueFd::reset` never retries `close()`
after `EINTR`, because Linux has already released the number by then.

**Q2. What is partial I/O, and how does the code deal with it?**

`send`, `write` and `recv` may move fewer bytes than requested, and that is not an error. `Upload::write` works on
a file, so it can simply loop until everything is stored. A non-blocking socket is different: `flushOutput` loops
until `EAGAIN`, then stops and keeps its position in `outPos_`. For file data, the position is in `fileOffset_` and
`fileRemaining_`. The next epoll event continues from there. `EINTR` means a signal interrupted the call, so the
code just tries again. A common bug is to treat a short write as failure, or to send from the start again.

**Q3. Why write to a temp file, `fsync`, rename, and then `fsync` the folder?**

Writing straight to the final name would let others download half a file, and a crash would leave it there.
`Upload::commit` first calls `fsync` on the temp file, so the data is on disk. Then it renames, which is atomic
within one filesystem: a reader sees the old file or the new one, never a mixture. The temp file is in the same
folder, so it is always the same filesystem. If the rename came before the data was safe, a power cut could leave
the final name on an empty file. The last `fsync` is on the folder, because the name is stored there and not in the
file. A download that is already running keeps the old file, since its open descriptor still points to it.

### Milestone 2: Thread pool

**Core idea.** A fixed set of threads takes jobs from one bounded queue. A mutex protects the queue. Condition
variables let threads sleep until there is something to do. The bound matters: if work arrives faster than it is
done, the producer waits, instead of memory growing without limit.

**Q1. Why does `ThreadPool` have two condition variables, and why does `wait` take a predicate?**

There are two different reasons to wait. Workers wait on `notEmpty_` for a job, and `submit` waits on `notFull_` for
space. With one shared variable, `notify_one` could wake the wrong kind of thread, and the right one would sleep on.
`wait` releases the mutex while sleeping and locks it again before returning. The predicate is needed because a
thread can wake for no reason, or another thread can take the job first. So `wait` checks the condition again after
every wake-up. The predicate also includes `stopping_`, so shutdown can wake everyone.

**Q2. How does the pool shut down without losing jobs or hanging?**

`shutdown` sets `stopping_` while holding the mutex, then calls `notify_all` on both condition variables. A worker
exits only when it is stopping *and* the queue is empty, so queued jobs still run. A blocked `submit` wakes and
returns `false`. Then `shutdown` joins every thread, and `joinable()` makes a second call harmless. The mutex is
needed for `stopping_` even though it is one `bool`. Without it there is a data race, and also a possible lost
wake-up: a worker could check the old value, miss the notification, and then sleep forever. The constructor also
calls `shutdown` if creating a thread fails, because destroying a joinable `std::thread` ends the program.

**Q3. A worker is using a connection while the server wants to drop it. Why is there no use-after-free?**

`EventLoop::connections_` holds a `shared_ptr`, and the job created in `dispatch` holds a copy. If the loop erases its
entry, the object lives until the job ends. The `shared_ptr` protects only the lifetime, not the contents, so the
connection's own mutex protects those. The timeout sweep doesn't delete anything either. It calls
`Connection::abort`, which shuts down the socket, and that wakes a worker to do the closing. Destruction order helps
too: `pool_` is the last member of `EventLoop`, so it is destroyed first, and no job outlives the other members.

### Milestone 3: Event loop

**Core idea.** Most connections are idle most of the time, so a thread for each would be wasteful. One thread asks
the kernel, through epoll, which sockets are ready. Sockets are non-blocking, so a worker never waits for a client.
The price is that code can no longer just wait in the middle of a request. `Connection` must remember where it was,
which makes it a state machine.

**Q1. What does `EPOLLONESHOT` do, and what if you removed it?**

It disarms a socket after one event, until `EventLoop::serve` re-arms it with `EPOLL_CTL_MOD`. So there is normally at
most one job per connection. Without it, epoll here is level-triggered: it would report the same ready socket again and
again while a worker is still busy with it. The queue would fill with duplicate jobs. There would be no data race,
though, because each job also locks the connection's mutex. The cost is wasted work, and workers stuck waiting for one
lock instead of serving others. If you remove the mutex as well, ThreadSanitizer reports races and uploads break.
Exercise 6 shows both cases.

**Q2. If only one job exists per connection, why does `Connection` need a mutex?**

The first reason is the timeout sweep. `EventLoop::sweep` runs on the loop thread and reads the connection's state and
times, possibly while a worker changes them. It uses `try_to_lock`, so the loop never waits: if a worker has the lock,
the connection is busy, and therefore not idle. The second reason is a short overlap. `serve` re-arms the socket while
its job still holds the lock, so another worker may get the next event at once. That worker waits until the first job
has left. The lock is almost always free, so it costs little.

**Q3. How do the states work when only part of the data arrives?**

`Connection::onReady` runs a loop with one step function per state. A step does what it can without waiting and says
whether to go again. If the socket has no data or no space, it returns `WantRead` or `WantWrite`, and `serve` arms that
event. All progress is in members: `in_` and `scanned_` for headers, `bodyRemaining_` for uploads, `outPos_` and
`fileOffset_` for sending. `scanned_` means the header search doesn't start again at the beginning for each packet.
`findHeadEnd` backs up 3 bytes, because the four-byte ending may be split across two reads. Epoll events carry an id
that is never reused, not the descriptor number, so a late event can't reach a different client.

### Milestone 4: Fast transfers

**Core idea.** A normal download copies data from the kernel into the program and back into the kernel. `sendfile`
leaves out our program. A turn limit keeps one large file from holding a worker. `Range` lets a broken download
continue. Memory stays flat because no buffer depends on the file size.

**Q1. What does `sendfile` save, and when does it not help?**

With `--no-sendfile`, `Connection::transferFile` calls `pread` into a 64 KiB buffer, then `send`. That is two system
calls and two copies between kernel and program for each piece. `sendfile` does it in one call, and the data never
enters our memory. It helps most when the file is already in the page cache. If the disk or the network is the limit,
the speed may be the same, and the difference shows in CPU use. It can't encrypt in our program, so built-in TLS would
lose this path. If a filesystem doesn't support it, the code sees `EINVAL` or `ENOSYS` and switches to the copy loop.
Real results belong in `bench/RESULTS.md`.

**Q2. Why stop after 1 MiB if there is more to send?**

A client on a fast link can empty the socket as fast as we fill it, so `sendfile` might never return `EAGAIN`. That worker
would be stuck with one client until the file is done. `kTurnBudget` limits one turn to 1 MiB of file or body data. Then
the socket is re-armed for `EPOLLOUT`, and the connection goes to the back of the queue. The cost is some extra
`epoll_ctl` calls and queue operations. A larger budget means less overhead but longer waits for others. Exercise 5
shows the effect with one worker.

**Q3. How does a resumed download avoid joining two different files?**

`curl -C -` sends `Range: bytes=N-`. `parseRange` turns that into a first and last byte, and the reply is 206 with
`Content-Range`. The danger is that the file was replaced in between. A client can send `If-Range` with the ETag from
the first try. If it doesn't match, `Connection::sendFile` ignores the range and sends the whole new file with 200. The
ETag is made from inode, size and modification time, so it is cheap but is not a checksum. The server can't force
clients to send `If-Range`. Plain `curl -C -` doesn't, so comparing checksums is still a good idea.

### Milestone 5: Safety and tests

**Core idea.** Every client may be slow, broken or hostile. So everything a client can use up needs a limit: header
size, body size, connections and time. The parser refuses unclear input instead of guessing. Tests and sanitizers check
this, but they only see the situations that they run.

**Q1. How do you stop `GET /files/../../etc/passwd`?**

There are several layers. `isValidFileName` allows only letters, digits, `.`, `_` and `-`, and no leading dot. So slashes
and `..` never reach the filesystem, and percent-encoding doesn't help, because `%` isn't allowed either. Files are opened
with `openat` relative to the folder's descriptor, and `O_NOFOLLOW` refuses a symlink. `FileStore::open` then calls
`fstat` on the open descriptor and accepts regular files only. Checking the descriptor avoids a race, because a name
could point to something else a moment later. `O_NONBLOCK` stops a named pipe from blocking a worker in `openat`.

**Q2. How does the server handle signals?**

There are two kinds. `SIGPIPE` is ignored in `setUpSignals`, because writing to a closed connection would otherwise kill
the whole server. `send` has the `MSG_NOSIGNAL` flag, but `sendfile` has no such flag, so ignoring the signal is really
needed. `SIGINT` and `SIGTERM` are blocked in every thread and read through a `signalfd`, which epoll watches like a
socket. So shutdown is normal code, without the strict limits of a signal handler. The mask is set before any thread
starts, because threads inherit it. `beginDrain` then closes the listener, and active transfers get up to 5 seconds.

**Q3. How do you stop clients that connect and then do almost nothing?**

There are two timeouts, both checked by `Connection::timedOut` from the sweep about every 500 ms. The header timeout
counts from the first header byte, so sending one byte now and then doesn't extend it. The idle timeout counts from the
last progress. For a slow download, `SIOCOUTQ` shows whether the client is still emptying the kernel's send buffer, and
that counts as progress too. `--max-connections` limits the total, and extra clients get a best-effort 503. There is a gap:
a client that uploads a body very slowly keeps resetting the idle timer. A minimum transfer rate would fix that.

### Milestone 6: Demo

**Core idea.** The server can deliver one HTML page with `--ui`, and that page uses the same API as `curl`. A browser adds
its own rules: it blocks scripts from reading other sites' replies unless the server allows it. The page is
`demo/index.html`, and `deploy/` has example files for Nginx, systemd and Docker.

**Q1. What is CORS, and why does the server answer `OPTIONS`?**

A browser doesn't let a page from one origin read replies from another, unless the server agrees. For requests such as
`PUT`, or with an `Authorization` header, the browser first sends an `OPTIONS` request to ask. `Connection::handleRequest`
compares the `Origin` header with `--cors-origin` and adds the headers only on an exact match. It adds `Vary: Origin`, so
a cache doesn't give one site's reply to another. By default no origin is set, so no CORS headers are sent. CORS is
not access control: `curl` ignores it. The bearer token protects uploads and deletes.

**Q2. The server rejects an upload. Why not just reply and close the socket?**

The client may still be sending. Closing a socket with unread data makes the kernel send a reset, which can destroy our
401 or 413 before the client reads it. So `stepSend` calls `shutdown(SHUT_WR)`, and the state becomes `Lingering`.
`stepLinger` reads and throws away what still arrives. `kLingerTime` limits this to about 5 seconds, so it can't be
abused forever. `Expect: 100-continue` avoids the problem for clients that use it, because they wait for permission
before sending the body.

**Q3. How would you put this on the public internet?**

Not directly, because it has no TLS, and the bearer token would travel as readable text. It listens on `127.0.0.1` by
default, with Nginx in front for HTTPS; `deploy/nginx.conf` is an example. `proxy_request_buffering off` makes Nginx pass
uploads on directly, instead of storing them first. The example also blocks `/metrics` from outside. Downloads and the
file list need no token, so anyone who reaches the server can read everything. For private files, that must change
first. There is one token for everybody, so there are no separate users.

## 5. Six exercises

Work in a copy, never in the project. Write down your prediction before each run.

```bash
mkdir -p /tmp/fs-lab && cd ~/projects/faststore
cp -r CMakeLists.txt include src tests /tmp/fs-lab/
cd /tmp/fs-lab && cp -r src src.orig
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j4
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DFASTSTORE_SANITIZE=thread && cmake --build build-tsan -j4
mkdir -p data && truncate -s 2G data/big.bin      # sparse: takes almost no disk space
```

To undo a change: `rm -r src && cp -r src.orig src`. Then build again.
"Start the server" means this command in a second terminal, in the same folder. The `env` part gives `SIGPIPE` its
normal behaviour, in case your terminal ignores it:

```bash
FASTSTORE_TOKEN=t env --default-signal=PIPE ./build/faststore --port 18099 --root data
```

Results marked **Seen** were checked in a copy of this code on this laptop. Timing can differ on yours.

### Exercise 1 (easy): weaken the file name check

In `isValidFileName`, remove `|| name.front() == '.'`.

```bash
cmake --build build -j4 && ./build/unit_tests --gtest_filter='FileStore*'
# start the server, then:
curl -i --path-as-is http://127.0.0.1:18099/files/..
```

**Seen:** three unit tests fail. The reply for `..` changes from 400 to 404, but no folder is exposed.
**Explain:** which later check in `FileStore::open` saved us? Then find out what happens to an uploaded file named
`.tmp-mine` when the server restarts. The answer is in the `FileStore` constructor.

### Exercise 2 (easy): break the RAII cleanup

In `Upload::discard`, delete the line that calls `unlinkat`.

```bash
cmake --build build -j4 && ./build/unit_tests --gtest_filter='FileStoreTest.*'
# start the server, then upload for one second only:
head -c 50M /dev/zero > up.bin
curl -m 1 --limit-rate 5M -T up.bin -H "Authorization: Bearer t" http://127.0.0.1:18099/files/up.bin
ls -A data; curl http://127.0.0.1:18099/files
```

**Seen:** two unit tests fail. A `.tmp-0` file stays in `data`, but `/files` doesn't list it. Restarting the server
removes it. **Explain:** why are both the destructor and the start-up cleanup needed?

### Exercise 3 (medium): let one client kill the server

In `setUpSignals` in `main.cpp`, remove the condition `::sigaction(SIGPIPE, &ignore, nullptr) != 0 ||`.
Save this as `hangup.py`:

```python
import socket, time
for _ in range(20):
    s = socket.create_connection(("127.0.0.1", 18099))
    s.sendall(b"GET /files/big.bin HTTP/1.1\r\nHost: x\r\n\r\n")
    s.recv(1000)
    s.shutdown(socket.SHUT_WR)
    s.close()
    time.sleep(0.05)
```

```bash
cmake --build build -j4
# start the server, then:
python3 hangup.py; curl http://127.0.0.1:18099/health
# start it again with --no-sendfile added, and repeat
```

**Seen:** the server dies from `SIGPIPE`, which the shell shows as exit status 141. With `--no-sendfile` it survives.
**Explain:** look at the flags of each `send` call, then look for the same flag on `sendfile`. Also seen: stopping a
`curl` download halfway did *not* kill it. Find out why. Hint: `ECONNRESET` and `EPIPE` are different errors.

### Exercise 4 (medium): make a data race

In `ThreadPool::shutdown`, remove the `std::lock_guard`, but keep `stopping_ = true;`.

```bash
cmake --build build-tsan -j4 && ./build-tsan/unit_tests --gtest_filter='ThreadPoolTest.*'
```

**Seen:** ThreadSanitizer reports a data race in `ThreadPool::shutdown`, in every run tried.
**Explain:** the report shows two stacks. Which thread reads, and which one writes? Then make `stopping_` a
`std::atomic<bool>` without the lock. Is the race report gone? Is the code correct now? Think about a worker that has
checked the predicate but is not asleep yet.

### Exercise 5 (medium): let one client take a whole worker

In `Connection.cpp`, change `kTurnBudget` to `1024ULL * 1024 * 1024 * 1024`. Save this as `stall.py`:

```python
import socket, threading, time, urllib.request

def drain():
    s = socket.create_connection(("127.0.0.1", 18099))
    s.sendall(b"GET /files/big.bin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    buf = bytearray(1 << 20)
    while s.recv_into(buf):
        pass

threads = [threading.Thread(target=drain) for _ in range(4)]
for t in threads: t.start()
time.sleep(0.05)
worst = 0
while any(t.is_alive() for t in threads):
    start = time.monotonic()
    urllib.request.urlopen("http://127.0.0.1:18099/health").read()
    worst = max(worst, time.monotonic() - start)
print(f"slowest /health while downloading: {worst * 1000:.0f} ms")
```

Run it before and after the change. Start the server with `--threads 1 --no-sendfile` added, then with `--threads 1` only.

**Seen:** the slowest `/health` reply gets many times slower after the change. The effect was much larger with
`--no-sendfile`. **Find out:** what does a budget of 64 KiB do to `/health`, and to the download speed? Why can the
effect differ between the two modes?

### Exercise 6 (hard): remove `EPOLLONESHOT`, then the mutex

**Step A.** In `EventLoop.cpp`, remove `EPOLLONESHOT` in both places: in `acceptClients` and in `serve`. To see
the cost, count the jobs. Add a global `long jobs = 0;` near the constants, `++jobs;` at the start of `dispatch`, and
print it to stderr in `beginDrain`. These all run on the loop thread, so the counter needs no lock.

```bash
cmake --build build -j4 && cmake --build build-tsan -j4
# start the server, then:
curl -o /dev/null http://127.0.0.1:18099/files/big.bin
# stop it with Ctrl+C and read the counter. Compare with the original code plus the counter.
```

**Seen:** many times more jobs for the same download. Now use `./build-tsan/faststore` instead. ThreadSanitizer
reported **no** race, and uploads were still correct.

**Step B.** Also remove the `std::lock_guard` in the job inside `dispatch`. Build again, then:

```bash
# start ./build-tsan/faststore in place of ./build/faststore, then:
head -c 30M /dev/urandom > up.bin
curl -m 20 -T up.bin -H "Authorization: Bearer t" http://127.0.0.1:18099/files/up.bin
curl -m 20 -o down.bin http://127.0.0.1:18099/files/up.bin; cmp up.bin down.bin
```

**Seen:** many data race reports, and the upload failed. Which functions are in the reports?

**Step C.** Put `EPOLLONESHOT` back, but leave the mutex out. Some runs with this change gave no report, although the
race with `sweep` is real. **Explain:** why does a clean ThreadSanitizer run not prove that there are no races? Then
try to make it appear. The sweep runs only every 500 ms, so you need transfers that are still busy at that moment.

## 6. Weak points an interviewer may attack

Agree with a correct criticism first. Then explain the trade-off, and say what you would change.

**"So you didn't write this."**
Correct, AI agents did. What I can show is that I understand it. Pick any function and I will explain it, or change it
now. *(Say this only after doing the exercises.)*

**"Your event loop can block."**
Yes. `EventLoop::dispatch` calls `submit`, which waits when all 1,024 queue places are taken. During that time, no new
clients, timeouts or shutdown signals are handled. It keeps memory bounded, and workers normally empty the queue
quickly. If all of them are waiting for the disk, the loop waits too.

**"`fsync` blocks a worker."**
Yes. Epoll doesn't help with normal files, so slow disk reads block a worker as well. If every worker is in `fsync`, even
`/health` waits. `sync_file_range` starts the writing early, which leaves less for the final `fsync`, but doesn't remove
the problem. A separate pool for disk work or `io_uring` would.

**"One loop and one queue won't scale to many cores."**
True at some point. All jobs go through one mutex, and one thread accepts all clients. One loop per core with
`SO_REUSEPORT` is the usual next step. I would measure first, to see whether this is really the limit.

**"A slow client can still hurt you."**
Partly. Slow headers are cut off. A very slow upload body is not, because each byte resets the idle timer. There is also
no limit per IP address, so one machine can use up `--max-connections`. I would add a minimum rate and a limit per address.

**"The disk can fill up although you check the space."**
Yes. `beginUpload` checks free space but doesn't reserve it, so several uploads can pass the check together. Later, one
gets `ENOSPC` from `write`, its temp file is removed, and the client gets 507. `fallocate` could reserve the space.

**"Two people upload the same name at once."**
Each has its own temp file, so the data never mixes. The last rename wins, and the first uploader isn't told. Supporting
`If-Match` with the ETag would let a client detect that.

**"Your token check is weak."**
It is simple: one shared token, with no users, expiry or rate limit on guesses. `sameSecret` compares without stopping early,
but it does return early when the length differs, so the length could leak. A long random token makes that harmless. Reading
files needs no token at all.

**"An error reply after an upload means that nothing was stored, right?"**
Not always. If the last `fsync` on the folder fails, `Upload::commit` returns an error and the client gets 500, but the
rename has already happened. The contract says this openly. Repeating the upload is safe.

**"What if memory runs out?"**
In a worker, `serve` catches the exception and drops only that client. On the loop thread, `acceptClients` and `dispatch`
also allocate, and nothing catches it there. It reaches `main`, and the server exits with code 1. That is a real gap,
although Linux often kills a process before an allocation fails.

**"Shutdown cuts off long downloads."**
Yes, after `kDrainTime`, which is 5 seconds. A client that waits longer must resume with `Range`. The time could be an option.

**"Are your benchmark numbers realistic?"**
Use only what is in `bench/RESULTS.md`, and say how it was measured. The benchmark runs on localhost, so there is no real
network. Check whether the file was in the page cache. If Nginx is faster in a test, say so and explain a possible reason.
If a number isn't in that file, the answer is "I haven't measured that."

**"Do the tests prove that it is correct?"**
No. The unit tests cover the parser, `FileStore` and `ThreadPool`. The Python tests check the running server.
`tests/acceptance.py` checks milestones 1 to 4 with large files. Sanitizers find only problems in code that actually ran.
Nothing here tests a real power cut, so the crash safety of `Upload::commit` rests on reasoning, not on a test.

**"Why not just use Nginx?"**
For production, use Nginx. This project exists to learn how such a server works inside. It leaves out HTTP/2, TLS, chunked
uploads, IPv6 and several ranges in one request.

## Quick self-test

Answer without looking. If you can't, open the named function.

1. Why does `workerLoop` run `job()` outside the lock?
2. Why is `workers_` the last member of `ThreadPool`, and `pool_` the last member of `EventLoop`?
3. Why does `sweep` use `try_to_lock`?
4. Why does `acceptClients` pause accepting when descriptors run out? What would epoll do otherwise?
5. Why does `Upload::commit` try `RENAME_NOREPLACE` first?
6. Why does `forEachEntry` open the folder again instead of using `dir_`?
7. Why does the `AccessLog` drop lines, while `ThreadPool::submit` waits?
8. Which calls happen between "1 MiB sent" and the next `sendfile` for the same client?

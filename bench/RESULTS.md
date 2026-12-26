# FastStore Benchmark Results

## Environment

- **CPU**: Intel(R) Core(TM) Ultra 7 155H (22 logical cores)
- **RAM**: 15.03 GiB (15755356 KiB)
- **Disk**: NVMe (MTFDKBA1T0QFM-1BD1AABGB, fs=btrfs)
- **Kernel**: 7.3.10-arch1-1 (x86_64)
- **Power profile**: governor=powersave, platform_profile=quiet, power-profiles-daemon=power-saver
- **Network**: localhost (127.0.0.1 loopback; throughput is higher than a real network)
- **Page cache**: 1 GB file: loaded into memory before every run. 5 GB file: removed from memory before every run, so it is read from disk. The measured share is listed with the raw results
- **Payload size**: 5G (5368709120 bytes) for large download, 1024 bytes for `wrk`
- **Runs per test**: 5 (reporting median; all raw runs listed below)
- **Worker count**: 22 (matched between FastStore `--threads` and Nginx `worker_processes`)

## Summary (Medians)

| Test | FastStore (`sendfile`) | FastStore (`--no-sendfile`) | Nginx (`sendfile on`) |
|---|---|---|---|
| 1 GB download, fully cached (`curl`) | 3510.50 MB/s, 0.10 s CPU, 4.80 MiB peak RSS | 1774.55 MB/s, 0.43 s CPU, 6.11 MiB peak RSS | 4138.04 MB/s, 0.06 s CPU, 99.51 MiB peak RSS |
| 5G download, read from disk (`curl`) | 1918.47 MB/s, 1.88 s CPU, 4.88 MiB peak RSS | 1296.54 MB/s, 3.18 s CPU, 6.19 MiB peak RSS | 2533.87 MB/s, 1.93 s CPU, 104.18 MiB peak RSS |
| 1 KB, 100 conns (`wrk`) | 357027 req/s, p99 0.44 ms, 46.05 s CPU, 5.02 MiB peak RSS | not run (N/A) | 606844 req/s, p99 2.28 ms, 52.93 s CPU, 114.38 MiB peak RSS |
| 1 KB, 1,000 conns (`wrk`) | 432628 req/s, p99 3.60 ms, 52.50 s CPU, 6.65 MiB peak RSS | not run (N/A) | 691966 req/s, p99 5.90 ms, 61.16 s CPU, 114.53 MiB peak RSS |

## Exact Commands & Raw Runs

Folder paths are shortened.

### FastStore (`sendfile`) — 1 GB Cached Download
- Server command: `build-main/faststore --host 127.0.0.1 --port 0 --root bench/faststore_bench_unqkmidw/root --threads 22 --no-access-log`
- Client command: `/usr/bin/curl -sS -o /dev/null -w %{speed_download}\n http://127.0.0.1:46749/files/cached.bin`
- File in page cache before each run (%): [100, 100, 100, 100, 100]
- Throughput raw (MB/s, 10^6 B/s): [3471.69, 3510.50, 3898.69, 3630.58, 3442.40] -> median **3510.50 MB/s**
- Server CPU seconds raw: [0.100, 0.100, 0.100, 0.110, 0.100] -> median **0.100 s**
- Server peak RSS (`VmHWM`): **4.80 MiB** (4912 KiB)

### FastStore (`sendfile`) — Large Download
- Server command: `build-main/faststore --host 127.0.0.1 --port 0 --root bench/faststore_bench_unqkmidw/root --threads 22 --no-access-log`
- Client command: `/usr/bin/curl -sS -o /dev/null -w %{speed_download}\n http://127.0.0.1:46749/files/big.bin`
- File in page cache before each run (%): [0, 0, 0, 0, 0]
- Throughput raw (MB/s, 10^6 B/s): [1918.47, 1893.01, 1929.71, 1913.85, 1920.75] -> median **1918.47 MB/s**
- Server CPU seconds raw: [1.900, 1.870, 1.880, 1.880, 1.870] -> median **1.880 s**
- Server peak RSS (`VmHWM`): **4.88 MiB** (4992 KiB)

### FastStore (`--no-sendfile`) — 1 GB Cached Download
- Server command: `build-main/faststore --host 127.0.0.1 --port 0 --root bench/faststore_bench_unqkmidw/root --threads 22 --no-access-log --no-sendfile`
- Client command: `/usr/bin/curl -sS -o /dev/null -w %{speed_download}\n http://127.0.0.1:41507/files/cached.bin`
- File in page cache before each run (%): [100, 100, 100, 100, 100]
- Throughput raw (MB/s, 10^6 B/s): [1718.63, 1774.55, 1745.03, 2024.44, 1925.01] -> median **1774.55 MB/s**
- Server CPU seconds raw: [0.440, 0.430, 0.440, 0.410, 0.430] -> median **0.430 s**
- Server peak RSS (`VmHWM`): **6.11 MiB** (6260 KiB)

### FastStore (`--no-sendfile`) — Large Download
- Server command: `build-main/faststore --host 127.0.0.1 --port 0 --root bench/faststore_bench_unqkmidw/root --threads 22 --no-access-log --no-sendfile`
- Client command: `/usr/bin/curl -sS -o /dev/null -w %{speed_download}\n http://127.0.0.1:41507/files/big.bin`
- File in page cache before each run (%): [0, 0, 0, 0, 0]
- Throughput raw (MB/s, 10^6 B/s): [1318.62, 1287.91, 1325.36, 1292.58, 1296.54] -> median **1296.54 MB/s**
- Server CPU seconds raw: [3.160, 3.180, 3.120, 3.200, 3.190] -> median **3.180 s**
- Server peak RSS (`VmHWM`): **6.19 MiB** (6340 KiB)

### FastStore — 1 KB, 100 Connections (`wrk`)
- Server command: `build-main/faststore --host 127.0.0.1 --port 0 --root bench/faststore_bench_unqkmidw/root --threads 22 --no-access-log`
- Client command: `wrk -t 22 -c 100 -d 5s --latency http://127.0.0.1:41227/files/small.bin`
- Requests/sec raw: [358591.49, 347350.32, 360498.44, 357026.64, 353674.83] -> median **357026.64 req/s**
- p99 latency raw: [427.00us, 553.00us, 435.00us, 447.00us, 441.00us] -> median **0.441 ms**
- Server CPU seconds raw: [46.050, 45.340, 45.930, 46.230, 46.680] -> median **46.050 s**
- Server peak RSS (`VmHWM`): **5.02 MiB** (5136 KiB)

### FastStore — 1 KB, 1,000 Connections (`wrk`)
- Server command: `build-main/faststore --host 127.0.0.1 --port 0 --root bench/faststore_bench_unqkmidw/root --threads 22 --no-access-log`
- Client command: `wrk -t 22 -c 1000 -d 5s --latency http://127.0.0.1:39823/files/small.bin`
- Requests/sec raw: [435868.68, 436874.64, 431184.59, 426643.76, 432628.00] -> median **432628.00 req/s**
- p99 latency raw: [3.78ms, 3.60ms, 3.72ms, 3.50ms, 3.58ms] -> median **3.600 ms**
- Server CPU seconds raw: [52.500, 52.830, 52.290, 52.150, 52.930] -> median **52.500 s**
- Server peak RSS (`VmHWM`): **6.65 MiB** (6808 KiB)

### Nginx — 1 GB Cached Download
- Server command: `nginx -p bench/faststore_bench_unqkmidw/ngx_dl -c bench/faststore_bench_unqkmidw/ngx_dl/nginx.conf`
- Client command: `/usr/bin/curl -sS -o /dev/null -w %{speed_download}\n http://127.0.0.1:34191/files/cached.bin`
- File in page cache before each run (%): [100, 100, 100, 100, 100]
- Throughput raw (MB/s, 10^6 B/s): [4317.83, 4138.04, 4312.11, 4107.93, 3985.25] -> median **4138.04 MB/s**
- Server CPU seconds raw: [0.050, 0.050, 0.060, 0.060, 0.060] -> median **0.060 s**
- Server peak RSS (`VmHWM`): **99.51 MiB** (101896 KiB)

### Nginx (`sendfile on`, `access_log off`) — Large Download
- Server command: `nginx -p bench/faststore_bench_unqkmidw/ngx_dl -c bench/faststore_bench_unqkmidw/ngx_dl/nginx.conf`
- Client command: `/usr/bin/curl -sS -o /dev/null -w %{speed_download}\n http://127.0.0.1:34191/files/big.bin`
- File in page cache before each run (%): [0, 0, 0, 0, 0]
- Throughput raw (MB/s, 10^6 B/s): [2240.51, 2533.87, 2704.79, 2759.27, 2426.16] -> median **2533.87 MB/s**
- Server CPU seconds raw: [2.210, 1.930, 1.880, 1.850, 2.060] -> median **1.930 s**
- Server peak RSS (`VmHWM`): **104.18 MiB** (106676 KiB)

### Nginx (`sendfile on`, `access_log off`) — 1 KB, 100 Connections (`wrk`)
- Server command: `nginx -p bench/faststore_bench_unqkmidw/ngx_100 -c bench/faststore_bench_unqkmidw/ngx_100/nginx.conf`
- Client command: `wrk -t 22 -c 100 -d 5s --latency http://127.0.0.1:53357/files/small.bin`
- Requests/sec raw: [607284.66, 568293.76, 606843.72, 589691.57, 616759.34] -> median **606843.72 req/s**
- p99 latency raw: [2.25ms, 2.06ms, 2.28ms, 2.35ms, 2.34ms] -> median **2.280 ms**
- Server CPU seconds raw: [55.650, 49.310, 52.930, 50.630, 53.260] -> median **52.930 s**
- Server peak RSS (`VmHWM`): **114.38 MiB** (117120 KiB)

### Nginx (`sendfile on`, `access_log off`) — 1 KB, 1,000 Connections (`wrk`)
- Server command: `nginx -p bench/faststore_bench_unqkmidw/ngx_1000 -c bench/faststore_bench_unqkmidw/ngx_1000/nginx.conf`
- Client command: `wrk -t 22 -c 1000 -d 5s --latency http://127.0.0.1:33069/files/small.bin`
- Requests/sec raw: [692143.31, 691205.73, 691966.15, 687403.18, 692495.31] -> median **691966.15 req/s**
- p99 latency raw: [6.99ms, 6.24ms, 5.90ms, 5.74ms, 5.89ms] -> median **5.900 ms**
- Server CPU seconds raw: [60.820, 61.280, 61.410, 61.160, 60.990] -> median **61.160 s**
- Server peak RSS (`VmHWM`): **114.53 MiB** (117280 KiB)

## Reading the results

- **Nginx is faster in every throughput test.** FastStore reaches about 85% of its speed for a cached
  download, 76% from disk, and 59% to 63% of its request rate for 1 KB files.
- **The likely reason for the small-file gap** is the design: every FastStore request crosses from the
  event loop to a worker (queue mutex, thread wake-up) and needs an extra `epoll_ctl` to re-arm the
  socket. An Nginx worker does everything on one thread. This follows from the code; it was not profiled.
- **`sendfile()` pays off.** For the cached file it gave 2.0 times the throughput of `--no-sendfile`
  with about a quarter of the server CPU time.
- **FastStore's p99 latency was lower** (0.44 ms against 2.28 ms at 100 connections), at a lower request rate.
- **Memory stayed under 7 MiB**, also during the 5 GB downloads. The Nginx figure adds up 22 worker
  processes and counts memory they share more than once, so it overstates what Nginx really uses.

**Limits of this test:** client and server ran on the same laptop and competed for the same cores, on
the `power-saver` profile with a desktop session open. Compare the numbers with each other, not with
other machines. `wrk` ran for 5 seconds per run. Memory is the kernel's own peak value (`VmHWM`), used
instead of `/usr/bin/time -v`, which reports the same kind of figure.

**The disk result varies.** In a later session on battery, four rounds of the 5 GB test gave 1,012 to
1,045 MB/s for FastStore and 1,209 to 1,550 MB/s for Nginx, well below the figures above. The other
results of those rounds were close to the ones above.

## Connections and coverage

`python3 bench/connections.py build/faststore` opened 10,000 connections and sent a request on each one,
twice. All 20,000 were answered. Server memory grew from 4,600 to 13,356 kB, or 897 bytes per connection
(`VmRSS`, without the kernel's socket buffers).

Coverage was measured with Clang on the unit, integration and regression tests together: 90.72% of
lines, 98.53% of functions, 86.11% of branches.

```bash
cmake -S . -B build-cov -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_CXX_FLAGS="-fprofile-instr-generate -fcoverage-mapping"
cmake --build build-cov -j
export LLVM_PROFILE_FILE="$PWD/build-cov/%p.profraw"
build-cov/unit_tests
python3 tests/integration_test.py build-cov/faststore
python3 tests/regression_test.py build-cov/faststore
llvm-profdata merge -sparse build-cov/*.profraw -o build-cov/all.prof
llvm-cov report build-cov/faststore -object build-cov/unit_tests -instr-profile=build-cov/all.prof src include
```

`bench/compare.py` runs FastStore and Nginx in alternating rounds and can require a power profile.

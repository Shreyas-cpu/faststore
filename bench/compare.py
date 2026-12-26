#!/usr/bin/env python3
"""FastStore and Nginx in alternating rounds.

Both servers run in every round, and the order flips each round, so a change in CPU speed
or temperature affects both. A round is dropped if the power profile was not the expected
one before and after every test in it.

  python3 bench/compare.py --nginx /usr/sbin/nginx --require-profile performance --output out.md
"""
import argparse
import shutil
import statistics
import subprocess
import tempfile
from pathlib import Path

import bench


def profile():
    try:
        return subprocess.run(["powerprofilesctl", "get"], capture_output=True, text=True).stdout.strip()
    except OSError:
        return "unknown"


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--server", default="build/faststore")
    p.add_argument("--nginx", required=True)
    p.add_argument("--wrk", default="wrk")
    p.add_argument("--rounds", type=int, default=5)
    p.add_argument("--require-profile", dest="profile", help="power profile every test must run in")
    p.add_argument("--output", required=True)
    a = p.parse_args()
    threads = bench.os.cpu_count()
    tmp = Path(tempfile.mkdtemp(prefix="faststore_bench_", dir=Path(a.output).resolve().parent))
    servers, rounds, dropped = [], [], 0
    try:
        root = tmp / "root"
        root.mkdir()
        bench.create_and_warm_files(root, 5 * 1024**3)
        fs = bench.FastStoreHandle(str(Path(a.server).resolve()), root, threads, [])
        servers.append(fs)
        root2 = tmp / "root2"  # FastStore locks its folder, so the second one gets a link to the same file
        root2.mkdir()
        (root2 / "cached.bin").hardlink_to(root / "cached.bin")
        plain = bench.FastStoreHandle(str(Path(a.server).resolve()), root2, threads, ["--no-sendfile"])
        servers.append(plain)
        ngx = bench.NginxHandle(a.nginx, root, tmp / "ngx", threads)
        servers.append(ngx)

        def download(s, name):
            r = bench.run_curl_download("curl", f"http://{s.host}:{s.port}/files/{name}", 1, s, root / name)
            return {"MB/s": r["mbps_median"], "CPU s": r["cpu_median"]}

        def load(s, conns):
            r = bench.run_wrk_bench(a.wrk, f"http://{s.host}:{s.port}/files/small.bin", conns, threads, 1, s)
            return {"req/s": r["rps_median"], "p99 ms": r["p99_ms_median"]}

        tests = [("1 GB from memory", lambda s: download(s, "cached.bin"), True),
                 ("5 GB from disk", lambda s: download(s, "big.bin"), False),
                 ("1 KB, 100 connections", lambda s: load(s, 100), False),
                 ("1 KB, 1,000 connections", lambda s: load(s, 1000), False)]
        for i in range(a.rounds):
            result, good = {}, True
            for test, run, with_plain in tests:
                order = [("FastStore", fs), ("Nginx", ngx)]
                if with_plain:
                    order.append(("FastStore --no-sendfile", plain))
                for name, s in order if i % 2 == 0 else reversed(order):
                    before = profile()
                    result[test, name] = run(s)
                    good = good and (a.profile is None or before == profile() == a.profile)
            if good:
                rounds.append(result)
            else:
                dropped += 1
            print(f"round {i + 1}: {'ok' if good else 'dropped, wrong power profile'}", flush=True)
        rss = {"FastStore": fs.peak_rss_kb() / 1024, "Nginx": ngx.peak_rss_kb() / 1024}
    finally:
        for s in servers:
            s.stop()
        shutil.rmtree(tmp)
    if not rounds:
        raise SystemExit("no usable round")
    out = [f"Rounds used: {len(rounds)}, dropped: {dropped}. Power profile: {a.profile or 'not checked'}.", "",
           "| Test | Server | Measure | Median | All rounds |", "|---|---|---|---|---|"]
    for test, name in rounds[0]:
        for unit in rounds[0][test, name]:
            v = [r[test, name][unit] for r in rounds]
            out.append(f"| {test} | {name} | {unit} | {statistics.median(v):,.2f} | {', '.join(f'{x:,.2f}' for x in v)} |")
    out += ["", "Peak memory over all tests: " + ", ".join(f"{k} {v:.1f} MiB" for k, v in rss.items()) + "."]
    Path(a.output).write_text("\n".join(out) + "\n")
    print("\n".join(out))


if __name__ == "__main__":
    main()

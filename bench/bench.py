#!/usr/bin/env python3
"""Benchmark runner for FastStore (and optional Nginx comparison)."""

from __future__ import annotations

import argparse
import os
import platform
import re
import resource
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional


CLK_TCK = os.sysconf("SC_CLK_TCK")
CACHED_SIZE = 1024 ** 3  # small enough to stay in memory, unlike the 5 GB file


def parse_size(spec: str) -> int:
    s = spec.strip().upper()
    multipliers = {
        "B": 1,
        "K": 1024,
        "KB": 1024,
        "M": 1024 ** 2,
        "MB": 1024 ** 2,
        "G": 1024 ** 3,
        "GB": 1024 ** 3,
    }
    match = re.match(r"^(\d+(?:\.\d+)?)\s*([A-Z]*)$", s)
    if not match:
        raise ValueError(f"invalid size specification: {spec!r}")
    num = float(match.group(1))
    unit = match.group(2) or "B"
    if unit not in multipliers:
        raise ValueError(f"unsupported size unit {unit!r} in {spec!r}")
    return int(num * multipliers[unit])


def is_executable(path: str) -> bool:
    if not path:
        return False
    resolved = shutil.which(path) if os.sep not in path else path
    return bool(resolved and os.path.isfile(resolved) and os.access(resolved, os.X_OK))


def resolve_tool(path: str) -> Optional[str]:
    if not path:
        return None
    resolved = shutil.which(path) if os.sep not in path else path
    if resolved and os.path.isfile(resolved) and os.access(resolved, os.X_OK):
        return os.path.abspath(resolved)
    return None


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def wait_port_ready(host: str, port: int, timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"timed out waiting for {host}:{port} to accept connections")


def read_proc_cpu_seconds(pid: int) -> float:
    with open(f"/proc/{pid}/stat", "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    rparen = text.rfind(")")
    if rparen == -1:
        return 0.0
    fields = text[rparen + 2 :].split()
    # Field 14 is utime, field 15 is stime (1-indexed); fields[0] is field 3 (state).
    utime = int(fields[11])
    stime = int(fields[12])
    return (utime + stime) / CLK_TCK


def read_proc_vmhwm_kb(pid: int) -> int:
    with open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("VmHWM:"):
                parts = line.split()
                if len(parts) >= 2:
                    return int(parts[1])
    return 0


def get_child_pids(ppid: int) -> List[int]:
    children: List[int] = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/stat", "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
            rparen = text.rfind(")")
            if rparen == -1:
                continue
            fields = text[rparen + 2 :].split()
            if int(fields[1]) == ppid:
                children.append(int(entry))
        except OSError:
            continue
    return children


def detect_disk_info(path: Path) -> str:
    st = os.stat(path)
    major = os.major(st.st_dev)
    minor = os.minor(st.st_dev)

    fstype = "unknown"
    best_mount = ""
    try:
        resolved = str(path.resolve())
        with open("/proc/mounts", "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                parts = line.split()
                if len(parts) >= 3:
                    mnt = parts[1].replace("\\040", " ")
                    if resolved == mnt or resolved.startswith(mnt.rstrip("/") + "/") or mnt == "/":
                        if len(mnt) > len(best_mount):
                            best_mount = mnt
                            fstype = parts[2]
    except OSError:
        pass

    if major == 0 and fstype == "btrfs":
        # btrfs reports a virtual device number, so ask the mount table for the real one.
        with open("/proc/mounts", "r", encoding="utf-8") as f:
            source = next(l.split()[0] for l in f if l.split()[1] == best_mount)
        rdev = os.stat(source).st_rdev
        major, minor = os.major(rdev), os.minor(rdev)
        sys_dev = Path(f"/sys/dev/block/{major}:{minor}")
    if major == 0:
        return f"{fstype} (virtual/non-block device)"

    sys_dev = Path(f"/sys/dev/block/{major}:{minor}")
    disk_kind = "block device"
    model = ""
    try:
        real_dev = sys_dev.resolve()
        # Partitions have a 'partition' attribute; queue/rotational lives on the parent disk.
        parent = real_dev.parent if (real_dev / "partition").exists() else real_dev
        rot_file = parent / "queue" / "rotational"
        if rot_file.exists():
            rot = rot_file.read_text(encoding="utf-8").strip()
            if rot == "0":
                disk_kind = "NVMe" if parent.name.startswith("nvme") else "SSD (non-rotational)"
            elif rot == "1":
                disk_kind = "HDD (rotational)"
        model_file = parent / "device" / "model"
        if model_file.exists():
            model = model_file.read_text(encoding="utf-8").strip()
    except OSError:
        pass

    if model:
        return f"{disk_kind} ({model}, fs={fstype})"
    return f"{disk_kind} (fs={fstype})"


def collect_system_info(workdir: Path) -> Dict[str, str]:
    cpu_model = "unknown"
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("model name") or line.startswith("Hardware"):
                    cpu_model = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass
    cores = os.cpu_count() or 1

    ram_str = "unknown"
    try:
        with open("/proc/meminfo", "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    kb = int(line.split()[1])
                    ram_str = f"{kb / (1024 ** 2):.2f} GiB ({kb} KiB)"
                    break
    except OSError:
        pass

    governors: List[str] = []
    gov_path = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    if gov_path.exists():
        try:
            governors.append(f"governor={gov_path.read_text(encoding='utf-8').strip()}")
        except OSError:
            pass
    acpi_prof = Path("/sys/firmware/acpi/platform_profile")
    if acpi_prof.exists():
        try:
            governors.append(f"platform_profile={acpi_prof.read_text(encoding='utf-8').strip()}")
        except OSError:
            pass
    if shutil.which("powerprofilesctl"):
        prof = subprocess.run(["powerprofilesctl", "get"], capture_output=True, text=True).stdout.strip()
        governors.append(f"power-profiles-daemon={prof}")
    power_profile = ", ".join(governors) if governors else "unknown (not exposed in /sys)"

    return {
        "cpu": f"{cpu_model} ({cores} logical cores)",
        "ram": ram_str,
        "disk": detect_disk_info(workdir),
        "kernel": f"{platform.release()} ({platform.machine()})",
        "power_profile": power_profile,
        "network": "localhost (127.0.0.1 loopback; throughput is higher than a real network)",
        "page_cache": "1 GB file: loaded into memory before every run. 5 GB file: removed from memory before every run, so it is read from disk. The measured share is listed with the raw results",
    }


class FastStoreHandle:
    """Starts FastStore on --port 0 and drains stderr so access logs cannot block."""

    def __init__(self, binary: str, root_dir: Path, workers: int, extra_args: List[str]) -> None:
        self.cmd = [
            binary,
            "--host",
            "127.0.0.1",
            "--port",
            "0",
            "--root",
            str(root_dir),
            "--threads",
            str(workers),
            "--no-access-log",  # Nginx runs with access_log off too
            *extra_args,
        ]
        self.proc = subprocess.Popen(
            self.cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self._stderr_tail: List[str] = []
        self._stderr_thread = threading.Thread(target=self._drain_stderr, daemon=True)
        self._stderr_thread.start()

        assert self.proc.stdout is not None
        line = self.proc.stdout.readline().decode("utf-8", errors="replace")
        m = re.match(r"^faststore listening on ([0-9.]+):(\d+)\r?\n$", line)
        if not m:
            self.stop()
            raise RuntimeError(
                f"faststore failed to print listening line: {line!r}; stderr={''.join(self._stderr_tail)}"
            )
        self.host = m.group(1)
        self.port = int(m.group(2))

    def _drain_stderr(self) -> None:
        assert self.proc.stderr is not None
        for raw in iter(self.proc.stderr.readline, b""):
            if len(self._stderr_tail) < 50:
                self._stderr_tail.append(raw.decode("utf-8", errors="replace"))

    def cpu_seconds(self) -> float:
        return read_proc_cpu_seconds(self.proc.pid)

    def peak_rss_kb(self) -> int:
        return read_proc_vmhwm_kb(self.proc.pid)

    def stop(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5.0)
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        self._stderr_thread.join(timeout=1.0)


class NginxHandle:
    """Starts Nginx with a temporary config using sendfile on, access_log off, and matching workers."""

    def __init__(self, binary: str, root_dir: Path, tmpdir: Path, workers: int) -> None:
        self.tmpdir = tmpdir
        self.workers = workers
        self.host = "127.0.0.1"
        self.port = pick_free_port()
        self.conf_path = tmpdir / "nginx.conf"

        for sub in (
            "logs",
            "nginx_client_body",
            "nginx_proxy",
            "nginx_fastcgi",
            "nginx_uwsgi",
            "nginx_scgi",
        ):
            (tmpdir / sub).mkdir(parents=True, exist_ok=True)

        conf = f"""daemon off;
worker_processes {workers};
pid {tmpdir}/nginx.pid;
error_log {tmpdir}/nginx_error.log warn;

events {{
    worker_connections 4096;
}}

http {{
    access_log off;
    sendfile on;
    tcp_nopush on;
    keepalive_timeout 65;
    keepalive_requests 100000000;  # the default closes every connection after 1000 requests

    client_body_temp_path {tmpdir}/nginx_client_body;
    proxy_temp_path {tmpdir}/nginx_proxy;
    fastcgi_temp_path {tmpdir}/nginx_fastcgi;
    uwsgi_temp_path {tmpdir}/nginx_uwsgi;
    scgi_temp_path {tmpdir}/nginx_scgi;

    server {{
        listen 127.0.0.1:{self.port};
        server_name localhost;

        location /files/ {{
            alias {root_dir}/;
        }}
    }}
}}
"""
        self.conf_path.write_text(conf, encoding="utf-8")
        self.cmd = [binary, "-p", str(tmpdir), "-c", str(self.conf_path)]
        self.proc = subprocess.Popen(
            self.cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            wait_port_ready(self.host, self.port, timeout=5.0)
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                if len(get_child_pids(self.proc.pid)) >= workers:
                    break
                time.sleep(0.05)
        except Exception:
            err = ""
            if self.proc.stderr and self.proc.poll() is not None:
                err = self.proc.stderr.read().decode("utf-8", errors="replace")
            self.stop()
            raise RuntimeError(f"nginx failed to start: {err}")

    def worker_pids(self) -> List[int]:
        pids = get_child_pids(self.proc.pid)
        return pids if pids else [self.proc.pid]

    def cpu_seconds(self) -> float:
        return sum(read_proc_cpu_seconds(pid) for pid in self.worker_pids())

    def peak_rss_kb(self) -> int:
        # Sum VmHWM across all nginx workers as required.
        return sum(read_proc_vmhwm_kb(pid) for pid in self.worker_pids())

    def stop(self) -> None:
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGQUIT)
            try:
                self.proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=3.0)
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()


def parse_wrk_latency_ms(token: str) -> float:
    m = re.match(r"^([0-9.]+)\s*(us|ms|s|m)$", token.strip())
    if not m:
        raise ValueError(f"unrecognized wrk latency token: {token!r}")
    val = float(m.group(1))
    unit = m.group(2)
    if unit == "us":
        return val / 1000.0
    if unit == "ms":
        return val
    if unit == "s":
        return val * 1000.0
    return val * 60000.0


def cached_percent(path: Path) -> float:
    """How much of the file is in the page cache right now, asked from the kernel."""
    out = subprocess.run(["fincore", "-b", "-n", "-r", "-o", "RES", str(path)],
                         capture_output=True, text=True, check=True).stdout
    return 100.0 * int(out.split()[0]) / path.stat().st_size


def set_cache_state(path: Path, in_memory: bool) -> None:
    """Give every run of every server the same start: all of the file in memory, or none."""
    with open(path, "rb") as f:
        if not in_memory:
            os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    for _ in range(3 if in_memory else 0):
        warm_file(path)
        if cached_percent(path) > 99.9:
            break


def run_curl_download(
    curl_bin: str,
    url: str,
    runs: int,
    server_handle: Any,
    path: Path,
) -> Dict[str, Any]:
    cached: List[float] = []
    mbps_vals: List[float] = []
    cpu_vals: List[float] = []
    rss_kb = 0
    exact_cmd = [curl_bin, "-sS", "-o", "/dev/null", "-w", "%{speed_download}\\n", url]

    for _ in range(runs):
        set_cache_state(path, in_memory=path.name == "cached.bin")
        cached.append(cached_percent(path))
        cpu_before = server_handle.cpu_seconds()
        res = subprocess.run(exact_cmd, capture_output=True, text=True, check=True)
        cpu_after = server_handle.cpu_seconds()
        speed_bps = float(res.stdout.strip().splitlines()[-1])
        mbps_vals.append(speed_bps / 1_000_000.0)
        cpu_vals.append(max(0.0, cpu_after - cpu_before))
        rss_kb = max(rss_kb, server_handle.peak_rss_kb())

    return {
        "status": "ok",
        "command": " ".join(exact_cmd),
        "cached_raw": cached,
        "mbps_raw": mbps_vals,
        "mbps_median": statistics.median(mbps_vals),
        "cpu_raw": cpu_vals,
        "cpu_median": statistics.median(cpu_vals),
        "peak_rss_mib": rss_kb / 1024.0,
        "peak_rss_kb": rss_kb,
    }


def run_wrk_bench(
    wrk_bin: str,
    url: str,
    connections: int,
    threads: int,
    runs: int,
    server_handle: Any,
    duration: str = "5s",
) -> Dict[str, Any]:
    rps_vals: List[float] = []
    p99_vals: List[float] = []
    p99_raw_tokens: List[str] = []
    cpu_vals: List[float] = []
    rss_kb = 0
    exact_cmd = [
        wrk_bin,
        "-t",
        str(min(threads, connections)),
        "-c",
        str(connections),
        "-d",
        duration,
        "--latency",
        url,
    ]

    for _ in range(runs):
        cpu_before = server_handle.cpu_seconds()
        res = subprocess.run(exact_cmd, capture_output=True, text=True, check=True)
        cpu_after = server_handle.cpu_seconds()
        out = res.stdout

        rps_m = re.search(r"Requests/sec:\s*([0-9.]+)", out)
        p99_m = re.search(r"^\s*99%\s+([0-9.]+\s*(?:us|ms|s|m))", out, re.MULTILINE)
        if "Non-2xx" in out or "Socket errors" in out:
            raise RuntimeError(f"wrk reported failed requests:\n{out}")
        if not rps_m or not p99_m:
            raise RuntimeError(f"failed to parse wrk output:\n{out}")

        rps_vals.append(float(rps_m.group(1)))
        p99_raw_tokens.append(p99_m.group(1).strip())
        p99_vals.append(parse_wrk_latency_ms(p99_m.group(1)))
        cpu_vals.append(max(0.0, cpu_after - cpu_before))
        rss_kb = max(rss_kb, server_handle.peak_rss_kb())

    return {
        "status": "ok",
        "command": " ".join(exact_cmd),
        "rps_raw": rps_vals,
        "rps_median": statistics.median(rps_vals),
        "p99_ms_raw": p99_vals,
        "p99_tokens_raw": p99_raw_tokens,
        "p99_ms_median": statistics.median(p99_vals),
        "cpu_raw": cpu_vals,
        "cpu_median": statistics.median(cpu_vals),
        "peak_rss_mib": rss_kb / 1024.0,
        "peak_rss_kb": rss_kb,
    }


def warm_file(path: Path) -> None:
    with open(path, "rb") as f:
        while f.read(4 * 1024 * 1024):
            pass


def create_and_warm_files(root_dir: Path, size_bytes: int) -> None:
    big_path = root_dir / "big.bin"
    cached_path = root_dir / "cached.bin"
    small_path = root_dir / "small.bin"

    # Write real blocks (not sparse) so page-cache warming and sendfile read real data.
    chunk = b"FastStoreBenchData0123456789ABCDEF" * (128 * 1024 // 34 + 1)
    chunk = chunk[: 4 * 1024 * 1024]  # 4 MiB
    for path, size in ((big_path, size_bytes), (cached_path, min(CACHED_SIZE, size_bytes))):
        remaining = size
        with open(path, "wb") as f:
            while remaining > 0:
                to_write = min(remaining, len(chunk))
                f.write(chunk[:to_write])
                remaining -= to_write
            f.flush()
            os.fsync(f.fileno())  # no write-back during the timed runs

    with open(small_path, "wb") as f:
        f.write(b"S" * 1024)

    # Explicitly warm both files in OS page cache before timed measurements.
    for p in (big_path, cached_path, small_path):
        warm_file(p)


def pick_temp_base(needed_bytes: int, output_path: Path) -> Path:
    # Prefer the output directory's filesystem when /tmp is RAM-backed (major == 0)
    # so a 5 GiB test file does not consume 5 GiB of tmpfs RAM.
    tmp_dir = Path(tempfile.gettempdir())
    out_dir = output_path.resolve().parent
    tmp_is_virtual = os.major(os.stat(tmp_dir).st_dev) == 0 if tmp_dir.exists() else True
    candidates = [out_dir, tmp_dir] if tmp_is_virtual else [tmp_dir, out_dir]
    for cand in candidates:
        try:
            cand.mkdir(parents=True, exist_ok=True)
            usage = shutil.disk_usage(cand)
            if usage.free >= int(needed_bytes * 1.1) + 64 * 1024 * 1024:
                return cand
        except OSError:
            continue
    return out_dir


def fmt_list(vals: List[float], decimals: int = 2) -> str:
    return ", ".join(f"{v:.{decimals}f}" for v in vals)


def build_markdown(
    sysinfo: Dict[str, str],
    size_label: str,
    size_bytes: int,
    runs: int,
    workers: int,
    results: Dict[str, Any],
) -> str:
    lines: List[str] = []
    lines.append("# FastStore Benchmark Results")
    lines.append("")
    lines.append("## Environment")
    lines.append("")
    lines.append(f"- **CPU**: {sysinfo['cpu']}")
    lines.append(f"- **RAM**: {sysinfo['ram']}")
    lines.append(f"- **Disk**: {sysinfo['disk']}")
    lines.append(f"- **Kernel**: {sysinfo['kernel']}")
    lines.append(f"- **Power profile**: {sysinfo['power_profile']}")
    lines.append(f"- **Network**: {sysinfo['network']}")
    lines.append(f"- **Page cache**: {sysinfo['page_cache']}")
    lines.append(f"- **Payload size**: {size_label} ({size_bytes} bytes) for large download, 1024 bytes for `wrk`")
    lines.append(f"- **Runs per test**: {runs} (reporting median; all raw runs listed below)")
    lines.append(f"- **Worker count**: {workers} (matched between FastStore `--threads` and Nginx `worker_processes`)")
    lines.append("")
    lines.append("## Summary (Medians)")
    lines.append("")
    lines.append("| Test | FastStore (`sendfile`) | FastStore (`--no-sendfile`) | Nginx (`sendfile on`) |")
    lines.append("|---|---|---|---|")

    def dl_cell(entry: Optional[Dict[str, Any]]) -> str:
        if not entry or entry.get("status") != "ok":
            reason = entry.get("reason", "not run") if entry else "not run"
            return f"not run ({reason})" if reason != "not run" else "not run"
        return (
            f"{entry['mbps_median']:.2f} MB/s, "
            f"{entry['cpu_median']:.2f} s CPU, "
            f"{entry['peak_rss_mib']:.2f} MiB peak RSS"
        )

    def wrk_cell(entry: Optional[Dict[str, Any]]) -> str:
        if not entry or entry.get("status") != "ok":
            reason = entry.get("reason", "not run") if entry else "not run"
            return f"not run ({reason})" if reason != "not run" else "not run"
        return (
            f"{entry['rps_median']:.0f} req/s, "
            f"p99 {entry['p99_ms_median']:.2f} ms, "
            f"{entry['cpu_median']:.2f} s CPU, "
            f"{entry['peak_rss_mib']:.2f} MiB peak RSS"
        )

    lines.append(
        f"| 1 GB download, fully cached (`curl`) | "
        f"{dl_cell(results.get('fs_sendfile_dl_cached'))} | "
        f"{dl_cell(results.get('fs_nosendfile_dl_cached'))} | "
        f"{dl_cell(results.get('nginx_dl_cached'))} |"
    )
    lines.append(
        f"| {size_label} download, read from disk (`curl`) | "
        f"{dl_cell(results.get('fs_sendfile_dl'))} | "
        f"{dl_cell(results.get('fs_nosendfile_dl'))} | "
        f"{dl_cell(results.get('nginx_dl'))} |"
    )
    lines.append(
        f"| 1 KB, 100 conns (`wrk`) | "
        f"{wrk_cell(results.get('fs_wrk_100'))} | not run (N/A) | "
        f"{wrk_cell(results.get('nginx_wrk_100'))} |"
    )
    lines.append(
        f"| 1 KB, 1,000 conns (`wrk`) | "
        f"{wrk_cell(results.get('fs_wrk_1000'))} | not run (N/A) | "
        f"{wrk_cell(results.get('nginx_wrk_1000'))} |"
    )
    lines.append("")
    lines.append("## Exact Commands & Raw Runs")
    lines.append("")

    sections = [
        ("FastStore (`sendfile`) — 1 GB Cached Download", "fs_sendfile_dl_cached", "dl"),
        ("FastStore (`sendfile`) — Large Download", "fs_sendfile_dl", "dl"),
        ("FastStore (`--no-sendfile`) — 1 GB Cached Download", "fs_nosendfile_dl_cached", "dl"),
        ("FastStore (`--no-sendfile`) — Large Download", "fs_nosendfile_dl", "dl"),
        ("FastStore — 1 KB, 100 Connections (`wrk`)", "fs_wrk_100", "wrk"),
        ("FastStore — 1 KB, 1,000 Connections (`wrk`)", "fs_wrk_1000", "wrk"),
        ("Nginx — 1 GB Cached Download", "nginx_dl_cached", "dl"),
        ("Nginx (`sendfile on`, `access_log off`) — Large Download", "nginx_dl", "dl"),
        ("Nginx (`sendfile on`, `access_log off`) — 1 KB, 100 Connections (`wrk`)", "nginx_wrk_100", "wrk"),
        ("Nginx (`sendfile on`, `access_log off`) — 1 KB, 1,000 Connections (`wrk`)", "nginx_wrk_1000", "wrk"),
    ]

    for title, key, kind in sections:
        lines.append(f"### {title}")
        entry = results.get(key)
        if not entry or entry.get("status") != "ok":
            reason = entry.get("reason", "not run") if entry else "not run"
            lines.append(f"- Status: **not run** ({reason})")
            lines.append("")
            continue
        lines.append(f"- Server command: `{entry['server_command']}`")
        lines.append(f"- Client command: `{entry['command']}`")
        if kind == "dl":
            lines.append(f"- File in page cache before each run (%): [{fmt_list(entry['cached_raw'], 0)}]")
            lines.append(f"- Throughput raw (MB/s, 10^6 B/s): [{fmt_list(entry['mbps_raw'])}] -> median **{entry['mbps_median']:.2f} MB/s**")
        else:
            lines.append(f"- Requests/sec raw: [{fmt_list(entry['rps_raw'])}] -> median **{entry['rps_median']:.2f} req/s**")
            lines.append(f"- p99 latency raw: [{', '.join(entry['p99_tokens_raw'])}] -> median **{entry['p99_ms_median']:.3f} ms**")
        lines.append(f"- Server CPU seconds raw: [{fmt_list(entry['cpu_raw'], 3)}] -> median **{entry['cpu_median']:.3f} s**")
        lines.append(f"- Server peak RSS (`VmHWM`): **{entry['peak_rss_mib']:.2f} MiB** ({entry['peak_rss_kb']} KiB)")
        lines.append("")

    return "\n".join(lines)


def parse_args(argv: List[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="FastStore benchmark suite")
    parser.add_argument("--server", default=None, help="Path to faststore server binary")
    parser.add_argument("--wrk", default=None, help="Path to wrk binary")
    parser.add_argument("--nginx", default=None, help="Optional path to nginx binary")
    parser.add_argument("--size", default=None, help="Large file size (default: 5G)")
    parser.add_argument("--runs", type=int, default=None, help="Number of runs per test (default: 5)")
    parser.add_argument("--output", default=None, help="Output markdown path (default: bench/RESULTS.md)")
    parser.add_argument(
        "positional",
        nargs="*",
        help="Optional positional args: server wrk [nginx] [size] [runs] [output]",
    )
    ns = parser.parse_args(argv)
    pos = ns.positional
    if ns.server is None:
        ns.server = pos[0] if len(pos) > 0 else "./build/faststore"
    if ns.wrk is None:
        ns.wrk = pos[1] if len(pos) > 1 else (shutil.which("wrk") or "")
    if ns.nginx is None:
        ns.nginx = pos[2] if len(pos) > 2 else (shutil.which("nginx") or "")
    if ns.size is None:
        ns.size = pos[3] if len(pos) > 3 else "5G"
    if ns.runs is None:
        ns.runs = int(pos[4]) if len(pos) > 4 else 5
    if ns.output is None:
        ns.output = pos[5] if len(pos) > 5 else "bench/RESULTS.md"
    return ns


def main() -> int:
    ns = parse_args(sys.argv[1:])
    if ns.runs < 1:
        print("error: --runs must be >= 1", file=sys.stderr)
        return 2

    try:
        size_bytes = parse_size(ns.size)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft < 4096 and hard >= 4096:
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(8192, hard), hard))

    workers = os.cpu_count() or 1
    output_path = Path(ns.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)

    server_bin = resolve_tool(ns.server)
    curl_bin = resolve_tool("curl")
    wrk_bin = resolve_tool(ns.wrk)
    nginx_bin = resolve_tool(ns.nginx)

    temp_base = pick_temp_base(size_bytes, output_path)
    tmpdir = Path(tempfile.mkdtemp(prefix="faststore_bench_", dir=temp_base))

    results: Dict[str, Any] = {}
    active_proc: Optional[Any] = None
    try:
        sysinfo = collect_system_info(tmpdir)
        root_dir = tmpdir / "root"
        root_dir.mkdir(parents=True, exist_ok=True)

        # Only materialize the huge test file if we actually have a server and curl to test it.
        if (server_bin or nginx_bin) and curl_bin:
            create_and_warm_files(root_dir, size_bytes)
        elif (server_bin or nginx_bin) and wrk_bin:
            (root_dir / "small.bin").write_bytes(b"S" * 1024)
        else:
            sysinfo["page_cache"] = "not run (no server/client test executed)"

        if not server_bin:
            for k in ("fs_sendfile_dl", "fs_nosendfile_dl", "fs_wrk_100", "fs_wrk_1000"):
                results[k] = {"status": "not run", "reason": f"server binary not found: {ns.server}"}
        else:
            if not curl_bin:
                results["fs_sendfile_dl"] = {"status": "not run", "reason": "curl not found"}
                results["fs_nosendfile_dl"] = {"status": "not run", "reason": "curl not found"}
            else:
                srv = FastStoreHandle(server_bin, root_dir, workers, [])
                active_proc = srv
                try:
                    for name, key in (("cached.bin", "fs_sendfile_dl_cached"), ("big.bin", "fs_sendfile_dl")):
                        url = f"http://{srv.host}:{srv.port}/files/{name}"
                        res = run_curl_download(curl_bin, url, ns.runs, srv, root_dir / name)
                        res["server_command"] = " ".join(srv.cmd)
                        results[key] = res
                finally:
                    srv.stop()
                    active_proc = None

                srv = FastStoreHandle(server_bin, root_dir, workers, ["--no-sendfile"])
                active_proc = srv
                try:
                    for name, key in (("cached.bin", "fs_nosendfile_dl_cached"), ("big.bin", "fs_nosendfile_dl")):
                        url = f"http://{srv.host}:{srv.port}/files/{name}"
                        res = run_curl_download(curl_bin, url, ns.runs, srv, root_dir / name)
                        res["server_command"] = " ".join(srv.cmd)
                        results[key] = res
                finally:
                    srv.stop()
                    active_proc = None

            if not wrk_bin:
                reason = f"wrk not found ({ns.wrk or 'not in PATH'})"
                results["fs_wrk_100"] = {"status": "not run", "reason": reason}
                results["fs_wrk_1000"] = {"status": "not run", "reason": reason}
            else:
                for conns, key in ((100, "fs_wrk_100"), (1000, "fs_wrk_1000")):
                    srv = FastStoreHandle(server_bin, root_dir, workers, [])
                    active_proc = srv
                    try:
                        res = run_wrk_bench(
                            wrk_bin,
                            f"http://{srv.host}:{srv.port}/files/small.bin",
                            conns,
                            workers,
                            ns.runs,
                            srv,
                        )
                        res["server_command"] = " ".join(srv.cmd)
                        results[key] = res
                    finally:
                        srv.stop()
                        active_proc = None

        if not nginx_bin:
            reason = f"nginx not found ({ns.nginx or 'not provided'})"
            for k in ("nginx_dl", "nginx_wrk_100", "nginx_wrk_1000"):
                results[k] = {"status": "not run", "reason": reason}
        else:
            if not curl_bin:
                results["nginx_dl"] = {"status": "not run", "reason": "curl not found"}
            else:
                ngx = NginxHandle(nginx_bin, root_dir, tmpdir / "ngx_dl", workers)
                active_proc = ngx
                try:
                    for name, key in (("cached.bin", "nginx_dl_cached"), ("big.bin", "nginx_dl")):
                        url = f"http://{ngx.host}:{ngx.port}/files/{name}"
                        res = run_curl_download(curl_bin, url, ns.runs, ngx, root_dir / name)
                        res["server_command"] = " ".join(ngx.cmd)
                        results[key] = res
                finally:
                    ngx.stop()
                    active_proc = None

            if not wrk_bin:
                reason = f"wrk not found ({ns.wrk or 'not in PATH'})"
                results["nginx_wrk_100"] = {"status": "not run", "reason": reason}
                results["nginx_wrk_1000"] = {"status": "not run", "reason": reason}
            else:
                for conns, key in ((100, "nginx_wrk_100"), (1000, "nginx_wrk_1000")):
                    ngx = NginxHandle(nginx_bin, root_dir, tmpdir / f"ngx_{conns}", workers)
                    active_proc = ngx
                    try:
                        res = run_wrk_bench(
                            wrk_bin,
                            f"http://{ngx.host}:{ngx.port}/files/small.bin",
                            conns,
                            workers,
                            ns.runs,
                            ngx,
                        )
                        res["server_command"] = " ".join(ngx.cmd)
                        results[key] = res
                    finally:
                        ngx.stop()
                        active_proc = None

        md = build_markdown(sysinfo, ns.size, size_bytes, ns.runs, workers, results)
        output_path.write_text(md, encoding="utf-8")
        print(f"wrote benchmark report to {output_path}")
    finally:
        if active_proc is not None:
            active_proc.stop()
        shutil.rmtree(tmpdir, ignore_errors=True)

    return 0


if __name__ == "__main__":
    sys.exit(main())

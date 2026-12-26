#!/usr/bin/env python3
"""Milestone checks from CLAUDE.md, run with real files and curl.

Usage: acceptance.py path/to/faststore [scratch folder]
Needs about 13 GB of free disk space for a short time.
"""
import concurrent.futures as cf
import hashlib
import os
import pathlib
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

MB = 1024 * 1024
TOKEN = "acceptance-token"
AUTH = ["-H", f"Authorization: Bearer {TOKEN}"]


class Server:
    def __init__(self, binary, folder, *args):
        self.proc = subprocess.Popen(
            [binary, "--port", "0", "--root", str(folder), "--no-access-log", *args],
            env={**os.environ, "FASTSTORE_TOKEN": TOKEN}, stdout=subprocess.PIPE, text=True)
        self.port = int(self.proc.stdout.readline().rsplit(":", 1)[1])
        self.url = f"http://127.0.0.1:{self.port}/files/"

    def status(self, key):
        text = pathlib.Path(f"/proc/{self.proc.pid}/status").read_text()
        return int(re.search(rf"^{key}:\s+(\d+)", text, re.M).group(1))

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.proc.send_signal(signal.SIGTERM)
        try:
            code = self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            raise
        if sys.exc_info()[0] is None:
            assert code == 0, f"server exit code {code}"


def curl(*args, check=True):
    return subprocess.run(["curl", "-sS", "--fail", *map(str, args)], check=check,
                          capture_output=True)


def sha(path):
    digest = hashlib.sha256()
    with open(path, "rb") as file:
        while block := file.read(4 * MB):
            digest.update(block)
    return digest.hexdigest()


def random_file(path, size):
    block = os.urandom(8 * MB)
    with open(path, "wb") as file:
        for i in range(0, size, len(block)):
            # A different start for every block, so swapped blocks change the checksum.
            file.write((i.to_bytes(8, "little") + block[8:])[:size - i])


def one_gigabyte(binary, work):
    random_file(work / "big.bin", 1024 * MB)
    with Server(binary, work / "root") as s:
        curl("-T", work / "big.bin", *AUTH, s.url + "big.bin")
        curl("-o", work / "copy.bin", s.url + "big.bin")
    a, b = sha(work / "big.bin"), sha(work / "copy.bin")
    assert a == b, "checksums differ"
    return f"sha256 matches ({a[:12]}...)"


def fifty_clients(binary, work):
    with Server(binary, work / "root") as s:
        def client(i):
            random_file(work / f"in{i}", 8 * MB)
            curl("-T", work / f"in{i}", *AUTH, f"{s.url}f{i}")
            curl("-o", work / f"out{i}", f"{s.url}f{i}")
            return sha(work / f"in{i}") == sha(work / f"out{i}")
        with cf.ThreadPoolExecutor(50) as pool:
            good = sum(pool.map(client, range(50)))
    assert good == 50, f"only {good} of 50 matched"
    return "50 of 50 checksums match (8 MB each, up and down)"


def idle_and_slow(binary, work):
    (work / "root").mkdir()
    random_file(work / "root" / "f.bin", 200 * MB)
    with Server(binary, work / "root", "--threads", "2") as s:
        def fetch():
            start = time.monotonic()
            curl("-o", "/dev/null", s.url + "f.bin")
            return time.monotonic() - start
        alone = min(fetch() for _ in range(3))
        idle = [socket.create_connection(("127.0.0.1", s.port)) for _ in range(1000)]
        slow = []
        for _ in range(50):  # ask for 200 MB, then never read it
            c = socket.create_connection(("127.0.0.1", s.port))
            c.sendall(b"GET /files/f.bin HTTP/1.1\r\nHost: x\r\n\r\n")
            slow.append(c)
        time.sleep(0.5)
        busy = min(fetch() for _ in range(3))
        for c in idle:  # still usable, not just still open
            c.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        alive = sum(c.recv(4096).startswith(b"HTTP/1.1 200") for c in idle)
        for c in idle + slow:
            c.close()
    assert alive == 1000, f"only {alive} idle connections still work"
    assert busy < alone * 3 + 0.5, f"slow clients held up a fast one: {alone:.2f}s -> {busy:.2f}s"
    return (f"1000 of 1000 idle connections still work; 200 MB took {alone:.2f}s alone, "
            f"{busy:.2f}s next to 1000 idle and 50 stalled clients (2 workers)")


def resume(binary, work):
    (work / "root").mkdir()
    random_file(work / "root" / "f.bin", 200 * MB)
    with Server(binary, work / "root") as s:
        part = work / "part.bin"
        curl("-m", "1", "--limit-rate", "60M", "-o", part, s.url + "f.bin", check=False)
        had = part.stat().st_size
        assert 0 < had < 200 * MB, "the first download was not interrupted"
        curl("-C", "-", "-o", part, s.url + "f.bin")
    assert sha(part) == sha(work / "root" / "f.bin"), "checksums differ"
    return f"cut off at {had // MB} MB, resumed with curl -C -, sha256 matches"


def flat_memory(binary, work, *flags):
    with open(work / "five.bin", "wb") as file:
        file.truncate(5 * 1024 * MB)  # sparse source: only the server's memory matters here
    with Server(binary, work / "root", *flags) as s:
        curl(s.url.replace("/files/", "/health"))
        before = s.status("VmRSS")
        curl("-T", work / "five.bin", *AUTH, s.url + "five.bin")
        up = s.status("VmHWM")
        curl("-o", "/dev/null", s.url + "five.bin")
        down = s.status("VmHWM")
    assert down - before < 20 * 1024, f"memory grew from {before} to {down} kB"
    return f"start {before} kB, peak after upload {up} kB, peak after download {down} kB"


CHECKS = {
    "M1 1 GB up and down": one_gigabyte,
    "M2 50 clients at once": fifty_clients,
    "M3 idle and slow clients": idle_and_slow,
    "M4 resume a download": resume,
    "M4 flat memory, 5 GB": flat_memory,
}


def main():
    binary = os.path.abspath(sys.argv[1])
    scratch = sys.argv[2] if len(sys.argv) > 2 else None
    failed = 0
    for name, check in CHECKS.items():
        work = pathlib.Path(tempfile.mkdtemp(prefix="faststore-check-", dir=scratch))
        start = time.monotonic()
        try:
            print(f"PASS  {name}: {check(binary, work)} [{time.monotonic() - start:.0f}s]", flush=True)
        except Exception as error:  # report every check, even after a failure
            failed += 1
            detail = getattr(error, "stderr", b"") or b""
            print(f"FAIL  {name}: {error} {detail.decode(errors='replace')}", flush=True)
        finally:
            shutil.rmtree(work)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

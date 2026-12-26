#!/usr/bin/env python3
"""One test for each bug found in review. Usage: regression_test.py path/to/faststore"""
import concurrent.futures as cf
import os
import re
import resource
import signal
import socket
import subprocess
import sys
import tempfile
import time

BINARY = os.path.abspath(sys.argv[1])
with open(BINARY, "rb") as binary:
    SANITIZED = re.search(rb"__[at]san_init", binary.read()) is not None
AUTH = b"Authorization: Bearer t\r\n"


class Server:
    def __init__(self, *args, stderr=subprocess.DEVNULL, limits=()):
        self.dir = tempfile.TemporaryDirectory(prefix="faststore-reg-")
        self.root = self.dir.name

        def set_limits():
            for which, value in limits:
                resource.setrlimit(which, (value, value))

        self.proc = subprocess.Popen(
            [BINARY, "--port", "0", "--root", self.root, *args], stdout=subprocess.PIPE,
            stderr=stderr, env={**os.environ, "FASTSTORE_TOKEN": "t"}, preexec_fn=set_limits)
        self.port = int(self.proc.stdout.readline().rsplit(b":", 1)[1])

    def file(self, name, size):
        with open(os.path.join(self.root, name), "wb") as f:
            f.write(b"x" * size)

    def connect(self, rcvbuf=None):
        s = socket.socket()
        if rcvbuf:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        s.settimeout(20)
        s.connect(("127.0.0.1", self.port))
        return s

    def ask(self, raw):
        with self.connect() as s:
            s.sendall(raw)
            data = b""
            while b"\r\n\r\n" not in data:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
            return data

    def status(self, raw):
        return int(self.ask(raw).split()[1])

    def rss_mib(self):
        with open(f"/proc/{self.proc.pid}/status") as f:
            return int(re.search(r"VmRSS:\s+(\d+)", f.read()).group(1)) / 1024

    def stop(self):
        self.proc.send_signal(signal.SIGTERM)
        start = time.monotonic()
        try:
            code = self.proc.wait(12)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise AssertionError("SIGTERM did not stop the server")
        self.dir.cleanup()
        assert code == 0, f"exit code {code}"
        return time.monotonic() - start

    def __enter__(self):
        return self

    def __exit__(self, kind, *_):
        if kind is None:
            self.stop()
        else:
            self.proc.kill()
            self.proc.wait()
            self.dir.cleanup()


def get(path, extra=b""):
    return b"GET " + path + b" HTTP/1.1\r\nHost: x\r\n" + extra + b"\r\n"


def put(name, body, extra=b""):
    return (b"PUT /files/" + name + b" HTTP/1.1\r\nHost: x\r\n" + AUTH + extra +
            b"Content-Length: %d\r\n\r\n" % len(body) + body)


def stalled_log_reader():
    r, w = os.pipe()  # nobody ever reads r
    with Server("--threads", "4", stderr=w) as s:
        os.close(w)
        for _ in range(100):
            with s.connect() as c:
                c.sendall(get(b"/health") * 100)
                seen = 0
                while seen < 100:
                    chunk = c.recv(65536)
                    assert chunk, "connection closed early"
                    seen += chunk.count(b'{"status":"ok"}')
        assert s.status(get(b"/health")) == 200
    os.close(r)


def slow_steady_download():
    with Server("--idle-timeout", "3") as s:
        s.file("f", 30_000_000)
        with s.connect() as c:
            c.sendall(get(b"/files/f"))
            total, end = 0, time.monotonic() + 14
            while time.monotonic() < end:  # about 50 KB/s
                chunk = c.recv(5000)
                assert chunk, f"cut off after {total} bytes"
                total += len(chunk)
                time.sleep(0.1)


def stopped_reader_is_closed():
    with Server("--idle-timeout", "2") as s:
        s.file("f", 30_000_000)
        with s.connect() as c:
            c.sendall(get(b"/files/f"))
            time.sleep(6)
            text = b""
            with s.connect() as m:
                m.sendall(get(b"/metrics", b"Connection: close\r\n"))
                while chunk := m.recv(65536):
                    text += chunk
            assert b"faststore_connections_open 1\n" in text, "a client that stopped reading is still open"


def pipelined_requests_and_header_timeout():
    with Server("--header-timeout", "2") as s:
        s.file("f", 24_000)
        with s.connect() as c:
            c.sendall(get(b"/files/f") * 150)
            time.sleep(5)
            c.settimeout(3)
            data = bytearray()
            while data.count(b"HTTP/1.1 200") < 150 or len(data) < 150 * 24_000:
                chunk = c.recv(1 << 20)
                assert chunk, f"closed after {data.count(b'HTTP/1.1 200')} of 150 replies"
                data += chunk


def partial_put_is_refused():
    with Server() as s:
        assert s.status(put(b"f", b"0123456789")) == 201
        assert s.status(put(b"f", b"6789", b"Content-Range: bytes 6-9/10\r\n")) == 400
        with open(os.path.join(s.root, "f"), "rb") as f:
            assert f.read() == b"0123456789", "the file was damaged"


def listing_memory_is_bounded():
    with Server() as s:
        # Sanitizer builds are many times slower and don't check the memory figure below.
        for i in range(2_000 if SANITIZED else 20_000):
            open(os.path.join(s.root, "%05d-%s" % (i, "n" * 60)), "w").close()
        clients = [s.connect(4096) for _ in range(150)]
        for c in clients:
            c.sendall(get(b"/files"))
        time.sleep(3)
        used = s.rss_mib()
        for c in clients:
            c.close()
        # 64 MiB of replies, plus a listing being built on each worker. Sanitizers keep freed
        # memory and add their own, so the number only means something in a normal build.
        if not SANITIZED:
            assert used < 250, f"{used:.0f} MiB for unread listings"
        time.sleep(1)
        assert s.status(get(b"/files")) == 200, "listing memory was not given back"


def low_file_limit():
    with Server(limits=[(resource.RLIMIT_NOFILE, 64)]) as s:
        s.file("f", 10)
        with s.connect() as first:
            first.sendall(get(b"/health"))
            first.recv(4096)
            idle = []
            for _ in range(80):
                idle.append(s.connect())
            time.sleep(0.5)
            first.sendall(get(b"/files/f"))
            assert first.recv(4096).startswith(b"HTTP/1.1 200"), "an existing client was refused"
            for c in idle:
                c.close()


def file_size_limit():
    with Server(limits=[(resource.RLIMIT_FSIZE, 100_000)]) as s:
        assert s.status(put(b"f", b"x" * 300_000)) == 413
        assert s.status(get(b"/health")) == 200
        assert os.listdir(s.root) == []


def aborted_requests_are_logged():
    s = Server(stderr=subprocess.PIPE)
    s.file("f", 30_000_000)
    with s.connect() as c:
        c.sendall(get(b"/files/f"))
        c.recv(1000)
    time.sleep(1)
    s.stop()
    assert re.search(rb"GET /files/f 200 \d+ [\d.]+ms aborted", s.proc.stderr.read())


def upload_over_a_folder():
    with Server() as s:
        os.mkdir(os.path.join(s.root, "dir"))
        assert s.status(put(b"dir", b"abc")) == 400
        os.rmdir(os.path.join(s.root, "dir"))


def protocol_details():
    with Server() as s:
        s.file("f", 10)
        with s.connect() as c:
            c.sendall(b"PUT /files/g HTTP/1.0\r\n" + AUTH + b"Expect: 100-continue\r\nContent-Length: 3\r\n\r\n")
            time.sleep(0.3)
            c.sendall(b"abc")
            assert c.recv(4096).startswith(b"HTTP/1.1 201"), "HTTP/1.0 client got 100 Continue"
        assert s.status(get(b"/files/f", b"Range: bytes=99999999999999999999-\r\n")) == 416
        assert s.status(get(b"/files/f", b"Range: bytes=0-99999999999999999999\r\n")) == 206
        assert s.status(b"GET /health HTTP/1.1\r\nHost: a b/@,c\r\n\r\n") == 400


def shutdown_with_idle_clients():
    s = Server()
    idle = [s.connect() for _ in range(200)]
    time.sleep(0.3)
    took = s.stop()
    assert took < 3, f"took {took:.1f}s"
    for c in idle:
        c.close()


TESTS = [stalled_log_reader, slow_steady_download, stopped_reader_is_closed,
         pipelined_requests_and_header_timeout, partial_put_is_refused, listing_memory_is_bounded,
         low_file_limit, file_size_limit, aborted_requests_are_logged, upload_over_a_folder,
         protocol_details, shutdown_with_idle_clients]


def run(test):
    try:
        test()
        return None
    except Exception as error:
        return f"{type(error).__name__}: {error}"


if __name__ == "__main__":
    failed = 0
    with cf.ThreadPoolExecutor(6) as pool:
        for test, error in zip(TESTS, pool.map(run, TESTS)):
            print("PASS" if error is None else "FAIL", test.__name__, error or "", flush=True)
            failed += error is not None
    sys.exit(1 if failed else 0)

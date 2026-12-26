#!/usr/bin/env python3
"""Integration tests for FastStore covering docs/CONTRACT.md."""

from __future__ import annotations

import concurrent.futures
import hashlib
import json
import os
import re
import resource
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from typing import Dict, List, Optional, Tuple


class TestFailure(AssertionError):
    pass


def assert_eq(actual, expected, msg: str = "") -> None:
    if actual != expected:
        prefix = f"{msg}: " if msg else ""
        raise TestFailure(f"{prefix}expected {expected!r}, got {actual!r}")


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        raise TestFailure(msg)


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class ServerProcess:
    """Manages one faststore server subprocess and drains its stderr access log."""

    def __init__(
        self,
        binary: str,
        args: List[str],
        env: Optional[Dict[str, str]] = None,
        timeout: float = 10.0,
    ) -> None:
        self.binary = binary
        self.args = args
        proc_env = os.environ.copy()
        if env is not None:
            proc_env.update(env)
        else:
            proc_env.pop("FASTSTORE_TOKEN", None)

        self.proc = subprocess.Popen(
            [binary, *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=proc_env,
        )
        self.stderr_lines: List[str] = []
        self._stderr_lock = threading.Lock()
        self._stderr_thread = threading.Thread(target=self._drain_stderr, daemon=True)
        self._stderr_thread.start()

        # Read the single readiness line on stdout with a bounded wait so a broken
        # binary cannot hang the test suite forever.
        line_box: List[bytes] = []
        err_box: List[BaseException] = []

        def read_ready() -> None:
            try:
                assert self.proc.stdout is not None
                line_box.append(self.proc.stdout.readline())
            except BaseException as exc:  # pragma: no cover
                err_box.append(exc)

        reader = threading.Thread(target=read_ready, daemon=True)
        reader.start()
        reader.join(timeout)
        if reader.is_alive():
            self.kill()
            raise TestFailure(f"timed out waiting for listening line; stderr={self.stderr_text()}")
        if err_box:
            self.kill()
            raise err_box[0]

        line = line_box[0].decode("utf-8", errors="replace") if line_box else ""
        match = re.match(r"^faststore listening on ([0-9.]+):(\d+)\r?\n$", line)
        if not match:
            self.kill()
            raise TestFailure(f"unexpected readiness line {line!r}; stderr={self.stderr_text()}")

        self.host = match.group(1)
        self.port = int(match.group(2))

    def _drain_stderr(self) -> None:
        assert self.proc.stderr is not None
        for raw in iter(self.proc.stderr.readline, b""):
            text = raw.decode("utf-8", errors="replace")
            with self._stderr_lock:
                self.stderr_lines.append(text)

    def stderr_text(self) -> str:
        with self._stderr_lock:
            return "".join(self.stderr_lines)

    def stop(self, sig: int = signal.SIGTERM, timeout: float = 5.0) -> int:
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
            try:
                rc = self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.kill()
                raise TestFailure(f"server did not exit within {timeout}s on signal {sig}")
        else:
            rc = self.proc.returncode
        self._stderr_thread.join(timeout=1.0)
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        return rc

    def kill(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=5.0)
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()


class HttpResponse:
    def __init__(
        self,
        version: str,
        status: int,
        reason: str,
        headers: List[Tuple[str, str]],
        body: bytes,
    ) -> None:
        self.version = version
        self.status = status
        self.reason = reason
        self.raw_headers = headers
        self.headers: Dict[str, str] = {}
        self.header_list: Dict[str, List[str]] = {}
        for k, v in headers:
            lk = k.lower()
            self.headers.setdefault(lk, v)
            self.header_list.setdefault(lk, []).append(v)
        self.body = body


def recv_until(sock: socket.socket, marker: bytes, buf: bytearray) -> bytes:
    while True:
        idx = buf.find(marker)
        if idx != -1:
            end = idx + len(marker)
            out = bytes(buf[:end])
            del buf[:end]
            return out
        chunk = sock.recv(65536)
        if not chunk:
            raise EOFError(f"connection closed before {marker!r}; buffered={bytes(buf)!r}")
        buf.extend(chunk)


def recv_exact(sock: socket.socket, n: int, buf: bytearray) -> bytes:
    while len(buf) < n:
        chunk = sock.recv(max(65536, n - len(buf)))
        if not chunk:
            raise EOFError(f"connection closed with {len(buf)}/{n} bytes read")
        buf.extend(chunk)
    out = bytes(buf[:n])
    del buf[:n]
    return out


def read_response(
    sock: socket.socket,
    method: str = "GET",
    buf: Optional[bytearray] = None,
    check_contract: bool = True,
) -> Tuple[HttpResponse, bytearray]:
    if buf is None:
        buf = bytearray()

    head_bytes = recv_until(sock, b"\r\n\r\n", buf)
    head_text = head_bytes[:-4].decode("iso-8859-1")
    lines = head_text.split("\r\n")
    status_line = lines[0]
    parts = status_line.split(" ", 2)
    assert_true(len(parts) >= 2 and parts[0].startswith("HTTP/1."), f"bad status line: {status_line!r}")
    version = parts[0]
    status = int(parts[1])
    reason = parts[2] if len(parts) > 2 else ""

    headers: List[Tuple[str, str]] = []
    for line in lines[1:]:
        assert_true(":" in line, f"malformed header line: {line!r}")
        name, val = line.split(":", 1)
        headers.append((name.strip(), val.strip()))

    header_map: Dict[str, str] = {}
    for k, v in headers:
        header_map.setdefault(k.lower(), v)

    body = b""
    if status == 100 or status == 204:
        pass
    elif method.upper() == "HEAD":
        # HEAD never carries a message body even though Content-Length describes the resource.
        pass
    elif "content-length" in header_map:
        cl = int(header_map["content-length"])
        body = recv_exact(sock, cl, buf)
    else:
        # Contract requires Content-Length on every response except 204 (and 100 interim).
        if check_contract:
            raise TestFailure(f"missing Content-Length on status {status}: {headers!r}")

    resp = HttpResponse(version, status, reason, headers, body)
    if check_contract and status != 100:
        verify_common_response_headers(resp, method)
    return resp, buf


def verify_common_response_headers(resp: HttpResponse, method: str) -> None:
    assert_eq(
        resp.headers.get("x-content-type-options"),
        "nosniff",
        f"X-Content-Type-Options on {resp.status}",
    )
    conn = resp.headers.get("connection", "").lower()
    assert_true(conn in ("keep-alive", "close"), f"unexpected Connection header {conn!r} on {resp.status}")
    if resp.status == 204:
        assert_true("content-length" not in resp.headers, "204 must not include Content-Length")
        assert_eq(resp.body, b"", "204 body must be empty")
    else:
        assert_true("content-length" in resp.headers, f"status {resp.status} missing Content-Length")
        cl = int(resp.headers["content-length"])
        if method.upper() != "HEAD":
            assert_eq(len(resp.body), cl, f"body length mismatch on status {resp.status}")

    if resp.status >= 400 and method.upper() != "HEAD":
        try:
            payload = json.loads(resp.body.decode("utf-8"))
        except Exception as exc:
            raise TestFailure(f"error {resp.status} body is not valid JSON: {resp.body!r} ({exc})")
        assert_true(
            isinstance(payload, dict) and isinstance(payload.get("error"), str) and len(payload["error"]) > 0,
            f"error {resp.status} JSON missing non-empty 'error' field: {payload!r}",
        )


def connect(host: str, port: int, timeout: float = 10.0) -> socket.socket:
    sock = socket.create_connection((host, port), timeout=timeout)
    sock.settimeout(timeout)
    return sock


def request(
    host: str,
    port: int,
    method: str,
    target: str,
    headers: Optional[Dict[str, str]] = None,
    body: bytes = b"",
    http11: bool = True,
    timeout: float = 10.0,
) -> HttpResponse:
    with connect(host, port, timeout=timeout) as sock:
        req_headers = dict(headers or {})
        if http11 and not any(k.lower() == "host" for k in req_headers):
            req_headers["Host"] = f"{host}:{port}"
        if body and not any(k.lower() == "content-length" for k in req_headers):
            req_headers["Content-Length"] = str(len(body))
        if not any(k.lower() == "connection" for k in req_headers):
            req_headers["Connection"] = "close"

        version = "HTTP/1.1" if http11 else "HTTP/1.0"
        head = [f"{method} {target} {version}"]
        for k, v in req_headers.items():
            head.append(f"{k}: {v}")
        raw = ("\r\n".join(head) + "\r\n\r\n").encode("ascii") + body
        sock.sendall(raw)
        resp, _ = read_response(sock, method=method)
        return resp


def expect_closed(sock: socket.socket, timeout: float = 3.0) -> None:
    sock.settimeout(timeout)
    data = sock.recv(1024)
    assert_eq(data, b"", "expected connection to be closed cleanly without extra bytes")


def test_cli_flags(binary: str, tmpdir: str) -> None:
    # --help exits 0
    help_proc = subprocess.run([binary, "--help"], capture_output=True, text=True, timeout=5)
    assert_eq(help_proc.returncode, 0, "--help exit code")
    assert_true(len(help_proc.stdout + help_proc.stderr) > 0, "--help should print usage")

    # Bad CLI values exit 2 with error message on stderr
    for bad_args in (["--port=notanumber"], ["--port=70000"], ["--unknown-flag"]):
        res = subprocess.run([binary, *bad_args], capture_output=True, text=True, timeout=5)
        assert_eq(res.returncode, 2, f"bad args {bad_args} exit code")
        assert_true(len(res.stderr.strip()) > 0, f"bad args {bad_args} stderr should not be empty")

    # --port=0 syntax, no FASTSTORE_TOKEN, no --ui, SIGINT clean shutdown
    root = os.path.join(tmpdir, "cli_root")
    os.makedirs(root, exist_ok=True)
    srv = ServerProcess(binary, ["--port=0", f"--root={root}", "--threads=2"], env={})
    try:
        r = request(srv.host, srv.port, "GET", "/")
        assert_eq(r.status, 404, "GET / without --ui")
        r = request(srv.host, srv.port, "HEAD", "/")
        assert_eq(r.status, 404, "HEAD / without --ui")

        # Without FASTSTORE_TOKEN configured, PUT and DELETE always return 401
        for auth in ({}, {"Authorization": "Bearer "}, {"Authorization": "Bearer anything"}):
            h = {"Content-Length": "3", **auth}
            r = request(srv.host, srv.port, "PUT", "/files/a.txt", headers=h, body=b"abc")
            assert_eq(r.status, 401, f"PUT without server token ({auth})")
            assert_eq(r.headers.get("www-authenticate"), "Bearer", "WWW-Authenticate header")

            r = request(srv.host, srv.port, "DELETE", "/files/a.txt", headers=auth)
            assert_eq(r.status, 401, f"DELETE without server token ({auth})")
            assert_eq(r.headers.get("www-authenticate"), "Bearer", "WWW-Authenticate header")
    finally:
        rc = srv.stop(sig=signal.SIGINT)
    assert_eq(rc, 0, "SIGINT exit code")


def test_core_api_and_ranges(host: str, port: int, token: str, ui_html: bytes) -> None:
    auth = {"Authorization": f"Bearer {token}"}

    # Health & UI & empty /files
    for method in ("GET", "HEAD"):
        r = request(host, port, method, "/health")
        assert_eq(r.status, 200, f"{method} /health")
        if method == "GET":
            assert_eq(json.loads(r.body), {"status": "ok"}, "GET /health body")

        r = request(host, port, method, "/")
        assert_eq(r.status, 200, f"{method} / with --ui")
        assert_eq(r.headers.get("content-type"), "text/html; charset=utf-8", "UI Content-Type")
        if method == "GET":
            assert_eq(r.body, ui_html, "UI body")

        r = request(host, port, method, "/files")
        assert_eq(r.status, 200, f"{method} /files empty")
        if method == "GET":
            assert_eq(json.loads(r.body), [], "empty /files JSON")

        r = request(host, port, method, "/metrics")
        assert_eq(r.status, 200, f"{method} /metrics")
        if method == "GET":
            text = r.body.decode("utf-8")
            for metric in (
                "faststore_connections_open",
                "faststore_connections_total",
                "faststore_requests_total",
                "faststore_bytes_sent_total",
                "faststore_bytes_received_total",
                "faststore_uptime_seconds",
            ):
                assert_true(metric in text, f"missing metric {metric}")

    # Unknown paths and 405 Method Not Allowed and OPTIONS
    assert_eq(request(host, port, "GET", "/does-not-exist").status, 404, "unknown path")
    assert_eq(request(host, port, "GET", "/files/missing.bin").status, 404, "missing file")
    assert_eq(request(host, port, "DELETE", "/files/missing.bin", headers=auth).status, 404, "delete missing")

    for path in ("/health", "/metrics", "/", "/files", "/files/missing.bin"):
        r = request(host, port, "OPTIONS", path)
        assert_eq(r.status, 204, f"OPTIONS {path}")
        assert_true("allow" in r.headers and len(r.headers["allow"]) > 0, f"OPTIONS {path} Allow header")

    for method, path in (("POST", "/health"), ("DELETE", "/health"), ("PUT", "/files"), ("POST", "/files/x.txt")):
        r = request(host, port, method, path)
        assert_eq(r.status, 405, f"{method} {path}")
        assert_true("allow" in r.headers and len(r.headers["allow"]) > 0, f"405 {method} {path} Allow header")

    # PUT 201 (new), 204 (replace), sorting in /files, 0-byte upload, DELETE 204
    r = request(host, port, "PUT", "/files/zebra.txt", headers=auth, body=b"zz")
    assert_eq(r.status, 201, "PUT new file")
    r = request(host, port, "PUT", "/files/alpha.txt", headers=auth, body=b"123")
    assert_eq(r.status, 201, "PUT second new file")
    r = request(host, port, "PUT", "/files/alpha.txt", headers=auth, body=b"1234")
    assert_eq(r.status, 204, "PUT replace existing file")
    r = request(host, port, "PUT", "/files/empty.bin", headers={**auth, "Content-Length": "0"}, body=b"")
    assert_eq(r.status, 201, "PUT 0-byte file")

    r = request(host, port, "GET", "/files")
    assert_eq(r.status, 200, "GET /files populated")
    assert_eq(
        json.loads(r.body),
        [
            {"name": "alpha.txt", "size": 4},
            {"name": "empty.bin", "size": 0},
            {"name": "zebra.txt", "size": 2},
        ],
        "/files sorted JSON",
    )

    # Range on 0-byte file is unsatisfiable (416)
    r = request(host, port, "GET", "/files/empty.bin", headers={"Range": "bytes=0-0"})
    assert_eq(r.status, 416, "Range on 0-byte file")
    assert_eq(r.headers.get("content-range"), "bytes */0", "416 Content-Range on 0-byte file")

    # Download + HEAD + Range + Resumed download + If-Range
    payload = os.urandom(128 * 1024 + 137)
    size = len(payload)
    r = request(host, port, "PUT", "/files/data.bin", headers=auth, body=payload)
    assert_eq(r.status, 201, "PUT data.bin")

    for method in ("GET", "HEAD"):
        r = request(host, port, method, "/files/data.bin")
        assert_eq(r.status, 200, f"{method} data.bin")
        assert_eq(r.headers.get("accept-ranges"), "bytes", "Accept-Ranges")
        assert_eq(r.headers.get("content-type"), "application/octet-stream", "Content-Type")
        assert_eq(r.headers.get("content-disposition"), 'attachment; filename="data.bin"', "Content-Disposition")
        assert_true(bool(r.headers.get("etag")), "ETag present")
        assert_eq(int(r.headers["content-length"]), size, "Content-Length matches file size")
        if method == "GET":
            assert_eq(sha256_hex(r.body), sha256_hex(payload), "full download SHA-256")
            etag = r.headers["etag"]

    # Resumed transfer: first half then second half
    split = 40000
    r1 = request(host, port, "GET", "/files/data.bin", headers={"Range": f"bytes=0-{split - 1}"})
    assert_eq(r1.status, 206, "first range 206")
    assert_eq(r1.headers.get("content-range"), f"bytes 0-{split - 1}/{size}", "first Content-Range")
    r2 = request(host, port, "GET", "/files/data.bin", headers={"Range": f"bytes={split}-"})
    assert_eq(r2.status, 206, "resume range 206")
    assert_eq(r2.headers.get("content-range"), f"bytes {split}-{size - 1}/{size}", "resume Content-Range")
    assert_eq(sha256_hex(r1.body + r2.body), sha256_hex(payload), "resumed range reassembly SHA-256")

    # Suffix range and clamped end range
    r_suf = request(host, port, "GET", "/files/data.bin", headers={"Range": "bytes=-500"})
    assert_eq(r_suf.status, 206, "suffix range")
    assert_eq(r_suf.headers.get("content-range"), f"bytes {size - 500}-{size - 1}/{size}", "suffix Content-Range")
    assert_eq(r_suf.body, payload[-500:], "suffix body")

    r_clamp = request(host, port, "GET", "/files/data.bin", headers={"Range": f"bytes={size - 100}-99999999"})
    assert_eq(r_clamp.status, 206, "clamped range")
    assert_eq(r_clamp.headers.get("content-range"), f"bytes {size - 100}-{size - 1}/{size}", "clamped Content-Range")
    assert_eq(r_clamp.body, payload[-100:], "clamped body")

    # Unsatisfiable ranges -> 416
    for rng in (f"bytes={size}-", f"bytes={size + 10}-{size + 20}"):
        r_bad = request(host, port, "GET", "/files/data.bin", headers={"Range": rng})
        assert_eq(r_bad.status, 416, f"unsatisfiable {rng}")
        assert_eq(r_bad.headers.get("content-range"), f"bytes */{size}", "416 Content-Range")

    # Non-bytes or multi-range -> ignored -> 200 whole file
    for rng in ("bytes=0-10,20-30", "items=0-10"):
        r_ign = request(host, port, "GET", "/files/data.bin", headers={"Range": rng})
        assert_eq(r_ign.status, 200, f"ignored range {rng}")
        assert_eq(len(r_ign.body), size, "ignored range returns full file")

    # If-Range matching vs non-matching
    r_match = request(
        host,
        port,
        "GET",
        "/files/data.bin",
        headers={"Range": "bytes=10-99", "If-Range": etag},
    )
    assert_eq(r_match.status, 206, "If-Range matching ETag")
    assert_eq(r_match.body, payload[10:100], "If-Range matching body")

    r_stale = request(
        host,
        port,
        "GET",
        "/files/data.bin",
        headers={"Range": "bytes=10-99", "If-Range": '"not-the-etag"'},
    )
    assert_eq(r_stale.status, 200, "If-Range mismatched ETag returns 200 whole file")
    assert_eq(len(r_stale.body), size, "If-Range mismatched body size")

    # Delete files created in this test
    for name in ("zebra.txt", "alpha.txt", "empty.bin", "data.bin"):
        assert_eq(request(host, port, "DELETE", f"/files/{name}", headers=auth).status, 204, f"DELETE {name}")


def test_security_validation_and_limits(host: str, port: int, token: str, root_dir: str) -> None:
    auth = {"Authorization": f"Bearer {token}"}

    # Wrong / missing / non-Bearer tokens
    for bad_auth in ({}, {"Authorization": "Bearer wrong-token"}, {"Authorization": "Basic dXNlcjpwYXNz"}):
        r = request(host, port, "PUT", "/files/auth_test.txt", headers={**bad_auth, "Content-Length": "1"}, body=b"x")
        assert_eq(r.status, 401, f"PUT bad auth {bad_auth}")
        assert_eq(r.headers.get("www-authenticate"), "Bearer", "401 WWW-Authenticate")

        r = request(host, port, "DELETE", "/files/auth_test.txt", headers=bad_auth)
        assert_eq(r.status, 401, f"DELETE bad auth {bad_auth}")
        assert_eq(r.headers.get("www-authenticate"), "Bearer", "401 WWW-Authenticate")

    # Parser errors before auth: both Content-Length and Transfer-Encoding -> 400; chunked -> 501
    with connect(host, port) as sock:
        sock.sendall(
            f"PUT /files/smug.txt HTTP/1.1\r\nHost: {host}:{port}\r\n"
            f"Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n".encode("ascii")
        )
        r, _ = read_response(sock, "PUT")
        assert_eq(r.status, 400, "both Content-Length and Transfer-Encoding")

    with connect(host, port) as sock:
        sock.sendall(
            f"PUT /files/chunk.txt HTTP/1.1\r\nHost: {host}:{port}\r\n"
            f"Transfer-Encoding: chunked\r\n\r\n".encode("ascii")
        )
        r, _ = read_response(sock, "PUT")
        assert_eq(r.status, 501, "Transfer-Encoding chunked")

    # PUT check order: 401 -> 400 name -> 411 no length -> 413 too large
    r = request(host, port, "PUT", "/files/..", headers={"Authorization": "Bearer wrong"})
    assert_eq(r.status, 401, "PUT check order: 401 before 400")

    r = request(host, port, "PUT", "/files/..", headers=auth)
    assert_eq(r.status, 400, "PUT check order: 400 name before 411")

    with connect(host, port) as sock:
        sock.sendall(
            f"PUT /files/nolength.txt HTTP/1.1\r\nHost: {host}:{port}\r\n"
            f"Authorization: Bearer {token}\r\n\r\n".encode("ascii")
        )
        r, _ = read_response(sock, "PUT")
        assert_eq(r.status, 411, "PUT without Content-Length -> 411")
        expect_closed(sock)

    # Oversized upload (> 20 MiB configured on main server) -> 413 and connection closed
    with connect(host, port) as sock:
        sock.sendall(
            f"PUT /files/toobig.bin HTTP/1.1\r\nHost: {host}:{port}\r\n"
            f"Authorization: Bearer {token}\r\nContent-Length: 20971521\r\n\r\n".encode("ascii")
        )
        r, _ = read_response(sock, "PUT")
        assert_eq(r.status, 413, "oversized upload -> 413")
        expect_closed(sock)

    # Body on any method other than PUT gives 413 if Content-Length > 0
    r = request(host, port, "GET", "/health", headers={"Content-Length": "5"}, body=b"hello")
    assert_eq(r.status, 413, "GET with non-zero body -> 413")
    r = request(host, port, "DELETE", "/files/x.txt", headers={**auth, "Content-Length": "1"}, body=b"x")
    assert_eq(r.status, 413, "DELETE with non-zero body -> 413")
    r = request(host, port, "GET", "/health", headers={"Content-Length": "0"})
    assert_eq(r.status, 200, "GET with Content-Length: 0 -> 200")

    # Path traversal, encoded dots/slashes, dotfiles, overlong names
    single_segment_bad = [
        ".",
        "..",
        ".hidden",
        ".gitignore",
        "%2e%2e",
        "%2E%2E",
        "a%2fb",
        "a%2Fb",
        "bad%20name",
        "a" * 256,
    ]
    for bad in single_segment_bad:
        r = request(host, port, "GET", f"/files/{bad}")
        assert_eq(r.status, 400, f"GET invalid filename {bad!r}")
        r = request(host, port, "PUT", f"/files/{bad}", headers={**auth, "Content-Length": "1"}, body=b"x")
        assert_eq(r.status, 400, f"PUT invalid filename {bad!r}")
        r = request(host, port, "DELETE", f"/files/{bad}", headers=auth)
        assert_eq(r.status, 400, f"DELETE invalid filename {bad!r}")

    for trav in ("/files/../etc/passwd", "/files/../../etc/passwd", "/files/%2e%2e%2fetc%2fpasswd"):
        r = request(host, port, "GET", trav)
        assert_true(r.status in (400, 404), f"traversal {trav!r} must return 400 or 404, got {r.status}")

    # Oversized headers (> 16 KiB) -> 431
    big_val = "x" * 1024
    big_headers = {f"X-Pad-{i}": big_val for i in range(18)}
    r = request(host, port, "GET", "/health", headers=big_headers)
    assert_eq(r.status, 431, "headers > 16 KiB -> 431")

    # > 100 headers -> 431
    many_headers = {f"X-H-{i}": "1" for i in range(105)}
    r = request(host, port, "GET", "/health", headers=many_headers)
    assert_eq(r.status, 431, "> 100 headers -> 431")

    # CORS allowed and denied
    allowed_origin = "https://app.example.com"
    r_cors = request(host, port, "GET", "/health", headers={"Origin": allowed_origin})
    assert_eq(r_cors.status, 200, "CORS GET")
    assert_eq(r_cors.headers.get("access-control-allow-origin"), allowed_origin, "CORS allow origin")
    assert_eq(r_cors.headers.get("vary"), "Origin", "CORS Vary")
    assert_eq(
        r_cors.headers.get("access-control-expose-headers"),
        "ETag, Content-Range, Accept-Ranges",
        "CORS expose headers",
    )

    r_opt = request(host, port, "OPTIONS", "/files/a.txt", headers={"Origin": allowed_origin})
    assert_eq(r_opt.status, 204, "CORS OPTIONS")
    assert_eq(r_opt.headers.get("access-control-allow-origin"), allowed_origin, "CORS OPTIONS origin")
    assert_eq(
        r_opt.headers.get("access-control-allow-methods"),
        "GET, HEAD, PUT, DELETE, OPTIONS",
        "CORS allow methods",
    )
    assert_eq(
        r_opt.headers.get("access-control-allow-headers"),
        "Authorization, Content-Type, Range, If-Range",
        "CORS allow headers",
    )

    for origin_hdr in ({"Origin": "https://evil.example.com"}, {}):
        for method, path in (("GET", "/health"), ("OPTIONS", "/files/a.txt")):
            r_deny = request(host, port, method, path, headers=origin_hdr)
            for hname in r_deny.headers:
                assert_true(
                    not hname.startswith("access-control-"),
                    f"unexpected CORS header {hname} for {origin_hdr}",
                )

    # Expect: 100-continue accepted vs rejected early
    with connect(host, port) as sock:
        body = b"expect-continue-payload-" * 50
        sock.sendall(
            (
                f"PUT /files/expect_ok.bin HTTP/1.1\r\nHost: {host}:{port}\r\n"
                f"Authorization: Bearer {token}\r\n"
                f"Expect: 100-continue\r\nContent-Length: {len(body)}\r\n"
                f"Connection: close\r\n\r\n"
            ).encode("ascii")
        )
        interim, buf = read_response(sock, "PUT", check_contract=False)
        assert_eq(interim.status, 100, "Expect: 100-continue interim 100")
        sock.sendall(body)
        final_r, _ = read_response(sock, "PUT", buf=buf)
        assert_eq(final_r.status, 201, "PUT after 100 Continue")

    assert_eq(request(host, port, "GET", "/files/expect_ok.bin").body, body, "verify 100-continue upload")
    assert_eq(request(host, port, "DELETE", "/files/expect_ok.bin", headers=auth).status, 204, "cleanup expect_ok")

    # Expect: 100-continue rejected early (bad token / bad name / too large) does NOT send 100
    for hdrs, expected_code in (
        ("Authorization: Bearer nope\r\nContent-Length: 10\r\n", 401),
        (f"Authorization: Bearer {token}\r\nContent-Length: 20971521\r\n", 413),
    ):
        with connect(host, port) as sock:
            sock.sendall(
                (
                    f"PUT /files/expect_rej.bin HTTP/1.1\r\nHost: {host}:{port}\r\n"
                    f"Expect: 100-continue\r\n{hdrs}\r\n"
                ).encode("ascii")
            )
            r, _ = read_response(sock, "PUT")
            assert_eq(r.status, expected_code, f"early reject Expect: 100-continue ({expected_code})")
            expect_closed(sock)

    # Interrupted upload leaves nothing visible and no temp file on disk
    with connect(host, port) as sock:
        sock.sendall(
            (
                f"PUT /files/interrupted.bin HTTP/1.1\r\nHost: {host}:{port}\r\n"
                f"Authorization: Bearer {token}\r\nContent-Length: 500000\r\n\r\n"
            ).encode("ascii")
            + b"partial-data-" * 200
        )
        # Wait until the upload has really started. Otherwise the check below could look
        # at the folder too early, see it empty, and prove nothing.
        deadline = time.monotonic() + 5.0
        while not os.listdir(root_dir) and time.monotonic() < deadline:
            time.sleep(0.005)
        assert_true(bool(os.listdir(root_dir)), "the upload should have created a temp file")
    # Give worker a moment to observe EOF and run Upload destructor cleanup
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        entries = os.listdir(root_dir)
        if not entries:
            break
        time.sleep(0.05)
    assert_eq(os.listdir(root_dir), [], "interrupted upload must leave no files or temp files on disk")
    assert_eq(request(host, port, "GET", "/files/interrupted.bin").status, 404, "interrupted file not downloadable")


def test_raw_socket_wire_cases(host: str, port: int, token: str) -> None:
    auth = {"Authorization": f"Bearer {token}"}

    # Request split into 1-byte pieces (both GET and PUT)
    with connect(host, port) as sock:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        raw_req = (
            f"PUT /files/bytewise.txt HTTP/1.1\r\nHost: {host}:{port}\r\n"
            f"Authorization: Bearer {token}\r\nContent-Length: 11\r\n"
            f"Connection: close\r\n\r\nhello-bytes"
        ).encode("ascii")
        for i in range(len(raw_req)):
            sock.sendall(raw_req[i : i + 1])
        r, _ = read_response(sock, "PUT")
        assert_eq(r.status, 201, "1-byte-at-a-time PUT")

    with connect(host, port) as sock:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        raw_get = (
            f"GET /files/bytewise.txt HTTP/1.1\r\nHost: {host}:{port}\r\nConnection: close\r\n\r\n"
        ).encode("ascii")
        for i in range(len(raw_get)):
            sock.sendall(raw_get[i : i + 1])
        r, _ = read_response(sock, "GET")
        assert_eq(r.status, 200, "1-byte-at-a-time GET")
        assert_eq(r.body, b"hello-bytes", "1-byte-at-a-time GET body")

    # Pipelined keep-alive requests sent in a single write
    with connect(host, port) as sock:
        pipelined = (
            f"GET /health HTTP/1.1\r\nHost: {host}:{port}\r\n\r\n"
            f"GET /files/bytewise.txt HTTP/1.1\r\nHost: {host}:{port}\r\n\r\n"
            f"GET /health HTTP/1.1\r\nHost: {host}:{port}\r\nConnection: close\r\n\r\n"
        ).encode("ascii")
        sock.sendall(pipelined)
        buf = bytearray()
        r1, buf = read_response(sock, "GET", buf=buf)
        r2, buf = read_response(sock, "GET", buf=buf)
        r3, buf = read_response(sock, "GET", buf=buf)
        assert_eq(r1.status, 200, "pipelined req 1")
        assert_eq(r1.headers.get("connection", "").lower(), "keep-alive", "pipelined req 1 keep-alive")
        assert_eq(r2.status, 200, "pipelined req 2")
        assert_eq(r2.body, b"hello-bytes", "pipelined req 2 body")
        assert_eq(r3.status, 200, "pipelined req 3")
        assert_eq(r3.headers.get("connection", "").lower(), "close", "pipelined req 3 close")
        expect_closed(sock)

    # Strict HTTP/1.1 parser checks: bare LF and missing Host -> 400
    with connect(host, port) as sock:
        sock.sendall(f"GET /health HTTP/1.1\nHost: {host}:{port}\r\n\r\n".encode("ascii"))
        r, _ = read_response(sock, "GET")
        assert_eq(r.status, 400, "bare LF -> 400")

    with connect(host, port) as sock:
        sock.sendall(b"GET /health HTTP/1.1\r\n\r\n")
        r, _ = read_response(sock, "GET")
        assert_eq(r.status, 400, "HTTP/1.1 missing Host -> 400")

    assert_eq(request(host, port, "DELETE", "/files/bytewise.txt", headers=auth).status, 204, "cleanup bytewise")


def test_parallel_and_scalability(host: str, port: int, token: str) -> None:
    auth = {"Authorization": f"Bearer {token}"}

    # 1) 50 parallel clients uploading, downloading, verifying SHA-256, and deleting
    def client_task(idx: int) -> None:
        name = f"parallel_{idx:02d}.bin"
        # Distinct deterministic 64 KiB payload per worker
        seed = f"faststore-worker-{idx}-".encode("ascii")
        data = (seed * ((65536 // len(seed)) + 1))[:65536]
        expected_hash = sha256_hex(data)

        r_put = request(host, port, "PUT", f"/files/{name}", headers=auth, body=data, timeout=20.0)
        assert_eq(r_put.status, 201, f"parallel PUT {name}")

        r_get = request(host, port, "GET", f"/files/{name}", timeout=20.0)
        assert_eq(r_get.status, 200, f"parallel GET {name}")
        assert_eq(sha256_hex(r_get.body), expected_hash, f"parallel SHA-256 {name}")

        r_del = request(host, port, "DELETE", f"/files/{name}", headers=auth, timeout=20.0)
        assert_eq(r_del.status, 204, f"parallel DELETE {name}")

    with concurrent.futures.ThreadPoolExecutor(max_workers=50) as pool:
        futures = [pool.submit(client_task, i) for i in range(50)]
        for fut in futures:
            fut.result()

    # 2) 500 idle connections open while a download works
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft < 1024 and hard >= 1024:
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(4096, hard), hard))

    idle_sockets: List[socket.socket] = []
    try:
        for _ in range(500):
            idle_sockets.append(connect(host, port, timeout=10.0))

        blob = os.urandom(1024 * 1024)
        assert_eq(request(host, port, "PUT", "/files/while_idle.bin", headers=auth, body=blob).status, 201)
        r_dl = request(host, port, "GET", "/files/while_idle.bin")
        assert_eq(r_dl.status, 200, "download while 500 idle connections open")
        assert_eq(sha256_hex(r_dl.body), sha256_hex(blob), "500-idle download SHA-256")
        assert_eq(request(host, port, "DELETE", "/files/while_idle.bin", headers=auth).status, 204)
    finally:
        for s in idle_sockets:
            s.close()

    # 3) Slow reader must not block fast readers
    big_blob = (b"0123456789abcdef" * 64) * (8 * 1024)  # 8 MiB
    assert_eq(request(host, port, "PUT", "/files/slowfast.bin", headers=auth, body=big_blob, timeout=20.0).status, 201)

    slow_sock = connect(host, port, timeout=10.0)
    try:
        # Shrink receive buffer so TCP backpressure stalls the server's sends for slow_sock
        slow_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow_sock.sendall(f"GET /files/slowfast.bin HTTP/1.1\r\nHost: {host}:{port}\r\n\r\n".encode("ascii"))
        # Read only the first chunk of headers/body and stop draining
        first = slow_sock.recv(1024)
        assert_true(first.startswith(b"HTTP/1.1 200 "), f"slow reader unexpected start: {first[:64]!r}")

        t0 = time.monotonic()
        for _ in range(4):
            r_fast = request(host, port, "GET", "/files/slowfast.bin", timeout=5.0)
            assert_eq(r_fast.status, 200, "fast reader while slow reader stalled")
            assert_eq(len(r_fast.body), len(big_blob), "fast reader size")
        elapsed = time.monotonic() - t0
        assert_true(elapsed < 10.0, f"fast readers took too long ({elapsed:.2f}s) while slow reader stalled")
    finally:
        slow_sock.close()

    assert_eq(request(host, port, "DELETE", "/files/slowfast.bin", headers=auth).status, 204)


def test_no_sendfile_and_enospc(binary: str, tmpdir: str) -> None:
    root = os.path.join(tmpdir, "nosf_root")
    os.makedirs(root, exist_ok=True)
    token = "nosf-secret-token"
    srv = ServerProcess(
        binary,
        [
            "--port",
            "0",
            "--root",
            root,
            "--threads",
            "2",
            "--no-sendfile",
            # Allow a huge max upload so a 1 EB Content-Length reaches FileStore::beginUpload() -> ENOSPC -> 507
            "--max-upload-bytes",
            "2000000000000000000",
        ],
        env={"FASTSTORE_TOKEN": token},
    )
    try:
        auth = {"Authorization": f"Bearer {token}"}
        blob = os.urandom(2 * 1024 * 1024 + 55)
        assert_eq(request(srv.host, srv.port, "PUT", "/files/nosf.bin", headers=auth, body=blob).status, 201)

        r_full = request(srv.host, srv.port, "GET", "/files/nosf.bin")
        assert_eq(r_full.status, 200, "--no-sendfile full GET")
        assert_eq(sha256_hex(r_full.body), sha256_hex(blob), "--no-sendfile SHA-256")

        r_part = request(srv.host, srv.port, "GET", "/files/nosf.bin", headers={"Range": "bytes=1000-5999"})
        assert_eq(r_part.status, 206, "--no-sendfile range 206")
        assert_eq(r_part.body, blob[1000:6000], "--no-sendfile range body")

        # 507 Insufficient Storage via Content-Length exceeding filesystem free space
        with connect(srv.host, srv.port) as sock:
            sock.sendall(
                (
                    f"PUT /files/too_much_space.bin HTTP/1.1\r\nHost: {srv.host}:{srv.port}\r\n"
                    f"Authorization: Bearer {token}\r\nContent-Length: 1000000000000000000\r\n\r\n"
                ).encode("ascii")
            )
            r_507, _ = read_response(sock, "PUT")
            assert_eq(r_507.status, 507, "insufficient disk space -> 507")
            expect_closed(sock)
    finally:
        rc = srv.stop(sig=signal.SIGTERM)
    assert_eq(rc, 0, "--no-sendfile server SIGTERM exit code")


def test_timeouts_and_max_connections(binary: str, tmpdir: str) -> None:
    root = os.path.join(tmpdir, "limits_root")
    os.makedirs(root, exist_ok=True)
    srv = ServerProcess(
        binary,
        [
            "--port",
            "0",
            "--root",
            root,
            "--threads",
            "2",
            "--max-connections",
            "4",
            "--header-timeout",
            "1",
            "--idle-timeout",
            "2",
        ],
        env={},
    )
    try:
        # Header timeout: incomplete header block must close without a reply
        with connect(srv.host, srv.port, timeout=5.0) as sock:
            sock.sendall(f"GET /health HTTP/1.1\r\nHost: {srv.host}:{srv.port}\r\n".encode("ascii"))
            expect_closed(sock, timeout=4.0)

        # Idle timeout: keep-alive connection with no next request closes without a reply
        with connect(srv.host, srv.port, timeout=5.0) as sock:
            sock.sendall(f"GET /health HTTP/1.1\r\nHost: {srv.host}:{srv.port}\r\n\r\n".encode("ascii"))
            r, _ = read_response(sock, "GET")
            assert_eq(r.status, 200, "initial keep-alive request before idle timeout")
            expect_closed(sock, timeout=5.0)

        # Max connections: hold 4 open connections, 5th gets 503 (best effort) and closes
        held: List[socket.socket] = []
        try:
            for _ in range(4):
                held.append(connect(srv.host, srv.port, timeout=5.0))
            with connect(srv.host, srv.port, timeout=5.0) as extra:
                extra.settimeout(3.0)
                buf = bytearray()
                # Read up to 503 response (best effort) and verify closed afterwards
                data = extra.recv(4096)
                if data:
                    buf.extend(data)
                    # Wait for full response if headers arrived
                    if b"\r\n\r\n" in buf:
                        head, rest = bytes(buf).split(b"\r\n\r\n", 1)
                        status_line = head.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
                        assert_true(" 503 " in status_line, f"expected 503 on max connections, got {status_line!r}")
                # Ensure server closes the rejected connection
                while extra.recv(1024):
                    pass
        finally:
            for s in held:
                s.close()
    finally:
        rc = srv.stop(sig=signal.SIGTERM)
    assert_eq(rc, 0, "limits server SIGTERM exit code")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <faststore-binary>", file=sys.stderr)
        return 2

    binary = sys.argv[1]
    if not os.path.isfile(binary) or not os.access(binary, os.X_OK):
        print(f"error: server binary not executable: {binary}", file=sys.stderr)
        return 2

    tmpdir = tempfile.mkdtemp(prefix="faststore_integ_")
    main_srv: Optional[ServerProcess] = None
    try:
        test_cli_flags(binary, tmpdir)

        root_dir = os.path.join(tmpdir, "main_root")
        os.makedirs(root_dir, exist_ok=True)
        ui_path = os.path.join(tmpdir, "index.html")
        ui_html = b"<!doctype html><html><body>FastStore</body></html>\n"
        with open(ui_path, "wb") as f:
            f.write(ui_html)

        token = "integration-secret-token-42"
        main_srv = ServerProcess(
            binary,
            [
                "--host",
                "127.0.0.1",
                "--port",
                "0",
                "--root",
                root_dir,
                "--threads",
                "4",
                "--max-upload-bytes",
                "20971520",
                "--cors-origin",
                "https://app.example.com",
                "--ui",
                ui_path,
            ],
            env={"FASTSTORE_TOKEN": token},
        )

        test_core_api_and_ranges(main_srv.host, main_srv.port, token, ui_html)
        test_security_validation_and_limits(main_srv.host, main_srv.port, token, root_dir)
        test_raw_socket_wire_cases(main_srv.host, main_srv.port, token)
        test_parallel_and_scalability(main_srv.host, main_srv.port, token)

        # Verify access log wrote at least one line per handled request on stderr
        stderr_log = main_srv.stderr_text()
        assert_true(len(stderr_log.strip().splitlines()) >= 10, "expected access log lines on stderr")

        rc = main_srv.stop(sig=signal.SIGTERM)
        main_srv = None
        assert_eq(rc, 0, "main server SIGTERM exit code")

        test_no_sendfile_and_enospc(binary, tmpdir)
        test_timeouts_and_max_connections(binary, tmpdir)
    finally:
        if main_srv is not None:
            main_srv.kill()
        shutil.rmtree(tmpdir, ignore_errors=True)

    print("all integration tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

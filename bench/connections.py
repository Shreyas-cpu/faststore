#!/usr/bin/env python3
"""Open 10,000 connections, send a request on each one twice, and measure server memory.

  python3 bench/connections.py build/faststore
"""
import re
import resource
import socket
import subprocess
import sys
import tempfile
import time

COUNT = 10_000
REQUEST = b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n"


def rss_kb(pid):
    with open(f"/proc/{pid}/status") as f:
        return int(re.search(r"VmRSS:\s+(\d+)", f.read())[1])


def ask_all(clients):
    for c in clients:
        c.sendall(REQUEST)
    return sum(c.recv(4096).startswith(b"HTTP/1.1 200") for c in clients)


hard = resource.getrlimit(resource.RLIMIT_NOFILE)[1]
resource.setrlimit(resource.RLIMIT_NOFILE, (COUNT * 2 + 1000, hard))
with tempfile.TemporaryDirectory() as root:
    server = subprocess.Popen(
        [sys.argv[1], "--port", "0", "--root", root, "--no-access-log", "--idle-timeout", "600",
         "--max-connections", str(COUNT + 1)],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    try:
        port = int(server.stdout.readline().rsplit(":", 1)[1])
        before = rss_kb(server.pid)
        clients = [socket.create_connection(("127.0.0.1", port)) for _ in range(COUNT)]
        first = ask_all(clients)
        time.sleep(2)
        after = rss_kb(server.pid)
        second = ask_all(clients)
    finally:
        server.terminate()
        server.wait()
print(f"{COUNT} open connections, answered {first} and {second}; "
      f"memory {before} -> {after} kB, {(after - before) * 1024 / COUNT:.0f} bytes per connection")
sys.exit(first != COUNT or second != COUNT)

#!/usr/bin/env python3
"""Memory per key (spec M5, definition of done): the same keys loaded into coreshard and into
Redis; then resident memory (RSS) per key for both, and Redis's own used_memory per key.

    python3 bench/memory_per_key.py [--keys 10000000] [--value-size 64]
        [--server build/release/coreshard-server] [--server-args "--threads 1"]
        [--redis redis-server] [--json out.json]

Keys are key:0000000000 up to the key count (14 bytes each), each value --value-size bytes, loaded
with pipelined MSETs of 100 pairs. RSS is read after the load: VmRSS from /proc for coreshard, and
Redis's own used_memory_rss. It includes the allocator's free lists and the server's baseline of a
few MiB, which is nothing at 10M keys. used_memory is what Redis's allocator reports as in use, so
it leaves out fragmentation. Prints a Markdown table, ready for results/notes.md; --json also
writes the rows for bench/plot.py (figure F5).

Standard library only. Each server runs alone, one after the other, on a free port.
"""

from __future__ import annotations

import argparse
import json
import shlex
import shutil
import socket
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

HOST = "127.0.0.1"
REPO_ROOT = Path(__file__).resolve().parents[1]
PAIRS_PER_MSET = 100
MSETS_PER_ROUND = 100  # 10,000 keys between waits for the replies


@dataclass
class Row:
    name: str
    keys: int
    rss_bytes: int
    used_memory: int | None


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def connect(port: int, process: subprocess.Popen[bytes], seconds: float = 15.0) -> socket.socket:
    deadline = time.monotonic() + seconds
    while True:
        if process.poll() is not None:
            sys.exit(f"the server exited with code {process.returncode} before listening")
        try:
            sock = socket.create_connection((HOST, port), timeout=60)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return sock
        except OSError:
            if time.monotonic() > deadline:
                sys.exit(f"nothing listened on {HOST}:{port} within {seconds:.0f} s")
            time.sleep(0.05)


def command(*args: bytes) -> bytes:
    parts = [b"*%d\r\n" % len(args)]
    for arg in args:
        parts.append(b"$%d\r\n%s\r\n" % (len(arg), arg))
    return b"".join(parts)


def read_reply(sock: socket.socket) -> bytes:
    """One reply: a simple string, error, integer or bulk string (all this script needs)."""
    data = b""
    while not data.endswith(b"\r\n"):
        chunk = sock.recv(1)
        if not chunk:
            sys.exit("the server closed the connection")
        data += chunk
    if data.startswith(b"$") and data != b"$-1\r\n":
        length = int(data[1:-2])
        body = b""
        while len(body) < length + 2:
            chunk = sock.recv(length + 2 - len(body))
            if not chunk:
                sys.exit("the server closed the connection")
            body += chunk
        return body[:-2]
    if data.startswith(b"-"):
        sys.exit(f"the server replied with an error: {data.decode(errors='replace').strip()}")
    return data[1:-2]


def load(sock: socket.socket, keys: int, value_size: int) -> None:
    # A whole key/value pair in RESP, minus the key's digits, is the same every time.
    tail = b"\r\n$%d\r\n%s\r\n" % (value_size, b"v" * value_size)
    header = b"*%d\r\n$4\r\nMSET\r\n" % (1 + 2 * PAIRS_PER_MSET)
    expected = b"+OK\r\n" * MSETS_PER_ROUND
    next_key = 0
    while next_key < keys:
        batch = []
        msets = 0
        while msets < MSETS_PER_ROUND and next_key < keys:
            pairs = min(PAIRS_PER_MSET, keys - next_key)
            batch.append(
                header if pairs == PAIRS_PER_MSET else b"*%d\r\n$4\r\nMSET\r\n" % (1 + 2 * pairs)
            )
            batch.extend(
                b"$14\r\nkey:%010d%s" % (i, tail) for i in range(next_key, next_key + pairs)
            )
            next_key += pairs
            msets += 1
        sock.sendall(b"".join(batch))
        want = expected[: 5 * msets]
        got = b""
        while len(got) < len(want):
            chunk = sock.recv(len(want) - len(got))
            if not chunk:
                sys.exit("the server closed the connection during the load")
            got += chunk
        if got != want:
            sys.exit(f"MSET failed: {got[:200]!r}")


def info(sock: socket.socket, section: bytes) -> dict[str, str]:
    sock.sendall(command(b"INFO", section))
    text = read_reply(sock).decode(errors="replace")
    fields = {}
    for line in text.splitlines():
        name, sep, value = line.partition(":")
        if sep:
            fields[name.strip()] = value.strip()
    return fields


def rss_of(pid: int) -> int:
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1]) * 1024
    sys.exit(f"no VmRSS for process {pid}")


def measure(name: str, argv: list[str], port: int, keys: int, value_size: int, redis: bool) -> Row:
    process = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        sock = connect(port, process)
        with sock:
            started = time.monotonic()
            load(sock, keys, value_size)
            sock.sendall(command(b"DBSIZE"))
            held = int(read_reply(sock))
            if held != keys:
                sys.exit(f"{name}: DBSIZE is {held:,} after loading {keys:,} keys")
            print(
                f"{name}: loaded {keys:,} keys in {time.monotonic() - started:.1f} s",
                file=sys.stderr,
            )
            memory = info(sock, b"memory") if redis else {}
            used = int(memory["used_memory"]) if "used_memory" in memory else None
            rss = int(memory["used_memory_rss"]) if "used_memory_rss" in memory else None
            return Row(name, keys, rss if rss is not None else rss_of(process.pid), used)
    finally:
        process.terminate()
        try:
            process.wait(timeout=60)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def version_of(argv: list[str]) -> str:
    try:
        out = subprocess.run([*argv, "--version"], capture_output=True, text=True, timeout=10)
    except OSError as error:
        sys.exit(f"can't run {argv[0]}: {error}")
    return out.stdout.strip().splitlines()[0] if out.stdout.strip() else argv[0]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--keys", type=int, default=10_000_000)
    parser.add_argument("--value-size", type=int, default=64)
    parser.add_argument("--server", default=str(REPO_ROOT / "build/release/coreshard-server"))
    parser.add_argument(
        "--server-args",
        default="--threads 1",
        help='extra coreshard arguments (default: "--threads 1")',
    )
    parser.add_argument("--redis", default="redis-server")
    parser.add_argument("--json", type=Path, help="also write the rows here, for bench/plot.py")
    args = parser.parse_args()
    if shutil.which(args.redis) is None and not Path(args.redis).exists():
        sys.exit(f"no {args.redis}: install Redis, or pass --redis /path/to/redis-server")

    rows = []
    port = free_port()
    server_argv = [args.server, "--port", str(port), *shlex.split(args.server_args)]
    coreshard_name = f"{version_of([args.server]).split(' (')[0]} ({args.server_args})"
    rows.append(measure(coreshard_name, server_argv, port, args.keys, args.value_size, False))
    port = free_port()
    redis_argv = [
        args.redis,
        "--port",
        str(port),
        "--bind",
        HOST,
        "--save",
        "",
        "--appendonly",
        "no",
    ]
    redis_name = version_of([args.redis]).replace("Redis server v=", "Redis ").split(" sha=")[0]
    rows.append(measure(redis_name, redis_argv, port, args.keys, args.value_size, True))

    if args.json is not None:
        rows_json = [
            {
                "name": row.name,
                "keys": row.keys,
                "value_size": args.value_size,
                "rss_bytes": row.rss_bytes,
                "used_memory": row.used_memory,
            }
            for row in rows
        ]
        args.json.write_text(json.dumps(rows_json, indent=2) + "\n")
    mib = 1024 * 1024
    print(f"Memory per key: {args.keys:,} keys of 14 bytes, values of {args.value_size} bytes.\n")
    print("| Server | RSS (MiB) | RSS per key (bytes) | used_memory per key (bytes) |")
    print("| --- | --- | --- | --- |")
    for row in rows:
        used = f"{row.used_memory / row.keys:.0f}" if row.used_memory is not None else "n/a"
        print(
            f"| {row.name} | {row.rss_bytes / mib:,.0f} | {row.rss_bytes / row.keys:.0f} | {used} |"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())

"""sn mode's invariants under load (spec M4 tests; DESIGN.md "Shared-nothing mode").

    python3 tests/stress/invariants.py                                     # sn, 4 shards
    python3 tests/stress/invariants.py --queue-capacity 8                  # M4 back-pressure
    python3 tests/stress/invariants.py --server build/tsan/coreshard-server
    python3 tests/stress/invariants.py --server build/asan/coreshard-server

It starts coreshard-server (--mode=sn --threads 4 unless told otherwise) and runs, against that
one server:

  ordering          Invariant 3. One connection pipelines 10,000 commands at once, SETs of
                    keys on every shard, then GETs and MGETs of them in another order; five rounds.
                    The replies must come back in request order and match.
  read-your-writes  Invariant 2. 16 connections, each on keys of its own, send 1,000,000
                    "SET k v" + "GET k" pairs back to back, 100 pairs per batch. Every GET must
                    return the value its connection set just before, whichever shard owns k. At
                    4 shards another shard owns k in about 3 pairs of 4: a client can't tell
                    which shard holds its connection, so it can't pick only remote keys.
  disconnect-storm  Invariant 4. 200 clients each send 1,000 commands that span shards and close
                    without reading a reply, half of them with a reset; three times. The server
                    must stay up and keep answering.

and then, as every stress test does, stops the server: it must exit 0 after SIGTERM and print no
sanitizer report, so under the asan preset nothing leaked (the Responses for the clients that left
were freed) and under the tsan preset no data race happened. Run with --queue-capacity 8, every
message squeezes through rings of 8 and the overflow lists behind them (invariant 5): nothing may
hang, and every reply must still be right.

Exit 0: every check passed. Exit 1: one failed. Exit 2: the server didn't start.
"""

from __future__ import annotations

import argparse
import multiprocessing
import random
import socket
import struct
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from concurrent.futures import ProcessPoolExecutor
from concurrent.futures.process import BrokenProcessPool

from server_process import (
    HOST,
    REPO_ROOT,
    Launched,
    add_server_options,
    binary,
    clean_exit,
    launch,
    server_args,
    stop,
)

sys.path.insert(0, str(REPO_ROOT / "tests" / "diff"))  # for resp_client, in workers too

from resp_client import Command, Reply, RespClient, encode  # noqa: E402

Check = tuple[bool, str]


def ordering(port: int, rounds: int = 5, commands: int = 10_000) -> Check:
    """Invariant 3: replies leave a connection in request order, whatever order shards answer in."""
    rng = random.Random(1)
    for round_ in range(rounds):
        keys = [b"order:%d:%d" % (round_, i) for i in range(commands // 2)]
        values = {key: b"%d" % rng.randrange(10**9) for key in keys}
        batch: list[Command] = [[b"SET", key, values[key]] for key in keys]
        expected: list[Reply] = [("+", b"OK")] * len(keys)
        shuffled = keys[:]
        rng.shuffle(shuffled)
        for i, key in enumerate(shuffled):
            if i % 10 == 9:  # every tenth: an MGET that gathers three keys from across the shards
                picked = rng.sample(keys, 3)
                batch.append([b"MGET", *picked])
                expected.append(("*", [("$", values[k]) for k in picked]))
            else:
                batch.append([b"GET", key])
                expected.append(("$", values[key]))
        with RespClient(HOST, port, timeout=120) as client:
            client.send(batch)  # all 10,000 at once
            got = [client.read() for _ in batch]
        for i, (reply, want) in enumerate(zip(got, expected, strict=True)):
            if reply != want:
                return False, f"round {round_}, reply {i}: got {reply!r}, expected {want!r}"
    return True, f"{rounds} x {commands:,} pipelined commands: every reply in order and right"


def write_then_read(port: int, connection: int, pairs: int, seed: int) -> str:
    """One connection's share of read-your-writes. Returns "" or the first failure."""
    rng = random.Random(seed * 1_000_003 + connection)
    sent = 0
    with RespClient(HOST, port, timeout=120) as client:
        while sent < pairs:
            n = min(100, pairs - sent)
            batch: list[Command] = []
            written = []
            for _ in range(n):
                # A key of this connection's own, so nobody else writes it in between.
                key = b"ryw:%d:%d" % (connection, rng.randrange(1000))
                value = b"%d:%d" % (connection, sent + len(written))
                batch += [[b"SET", key, value], [b"GET", key]]
                written.append((key, value))
            client.send(batch)
            for key, value in written:
                set_reply, get_reply = client.read(), client.read()
                if set_reply != ("+", b"OK") or get_reply != ("$", value):
                    return (
                        f"connection {connection}: SET {key!r} {value!r} then GET -> {get_reply!r}"
                    )
            sent += n
    return ""


def read_your_writes(port: int, total_pairs: int = 1_000_000, connections: int = 16) -> Check:
    """Invariant 2: a connection always sees its own writes, whichever shard owns the key."""
    per_connection = total_pairs // connections
    context = multiprocessing.get_context("spawn")  # workers start clean, without our sockets
    with ProcessPoolExecutor(max_workers=min(8, connections), mp_context=context) as pool:
        futures = [
            pool.submit(write_then_read, port, c, per_connection, 0) for c in range(connections)
        ]
        failures = [failure for future in futures if (failure := future.result())]
    if failures:
        return False, failures[0]
    return True, f"{per_connection * connections:,} SET-then-GET pairs: every GET saw its SET"


def storm_client(port: int, seed: int) -> socket.socket:
    """Connects, sends 1,000 commands spanning shards, and returns the socket, unread."""
    rng = random.Random(seed)
    batch: list[Command] = []
    for i in range(1000):
        key = b"storm:%d" % rng.randrange(10_000)
        kind = i % 5
        if kind == 0:
            batch.append([b"SET", key, b"x" * rng.randrange(1, 200)])
        elif kind == 1:
            batch.append([b"GET", key])
        elif kind == 2:
            batch.append([b"MGET", *(b"storm:%d" % rng.randrange(10_000) for _ in range(5))])
        elif kind == 3:
            batch.append([b"DEL", *(b"storm:%d" % rng.randrange(10_000) for _ in range(3))])
        else:
            batch.append([b"DBSIZE"])
    sock = socket.create_connection((HOST, port))
    sock.sendall(b"".join(encode(command) for command in batch))
    return sock


def disconnect_storm(port: int, clients: int = 200, rounds: int = 3) -> Check:
    """Invariant 4: Responses for connections that have gone are dropped, and nothing else."""
    for round_ in range(rounds):
        sockets = []
        for c in range(clients):
            sock = storm_client(port, round_ * clients + c)
            if c % 2 == 0:  # close with a reset (RST) instead of a FIN
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            sockets.append(sock)
            if len(sockets) == 20:
                for s in sockets:
                    s.close()
                sockets.clear()
        for s in sockets:
            s.close()
        with RespClient(HOST, port, timeout=120) as client:
            if client.call(b"PING") != ("+", b"PONG"):
                return False, f"round {round_}: the server stopped answering"
            reply = client.call(b"SET", b"storm:check", b"alive")
            if reply != ("+", b"OK") or client.call(b"GET", b"storm:check") != ("$", b"alive"):
                return False, f"round {round_}: SET then GET failed after the storm"
    total = clients * rounds
    return True, f"{total} clients left mid-stream ({total * 1000:,} commands): server still fine"


TESTS: dict[str, Callable[[int], Check]] = {
    "ordering": ordering,
    "read-your-writes": read_your_writes,
    "disconnect-storm": disconnect_storm,
}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    add_server_options(parser, mode="sn", threads=4)
    parser.add_argument(
        "--only", choices=sorted(TESTS), action="append", help="run just this test (repeatable)"
    )
    args = parser.parse_args(argv)
    names = args.only or list(TESTS)

    with tempfile.TemporaryFile() as log:
        try:
            server = launch(binary(args), server_args(args), log)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
            print(f"SETUP FAILED: {error}", file=sys.stderr)
            return 2
        return run(args, server, names)


def run(args: argparse.Namespace, server: Launched, names: list[str]) -> int:
    print(f"server:  {server.version} {' '.join(server_args(args))}")
    checks: list[Check] = []
    try:
        for name in names:
            started = time.monotonic()
            try:
                ok, text = TESTS[name](server.port)
            except (OSError, BrokenProcessPool) as error:  # a connection reset or timed out
                ok, text = False, f"{type(error).__name__}: {error}"
            checks.append((ok, f"{name}: {text} ({time.monotonic() - started:.1f} s)"))
            print(f"  {'ok  ' if ok else 'FAIL'}  {checks[-1][1]}", flush=True)
    finally:
        code, output = stop(server)
    checks.append(clean_exit(code, output))
    print(f"  {'ok  ' if checks[-1][0] else 'FAIL'}  {checks[-1][1]}")
    if not checks[-1][0]:
        print("\n".join(f"    {line}" for line in output.splitlines()[-30:]))
    if all(ok for ok, _ in checks):
        print("PASS")
        return 0
    print("FAIL")
    return 1


if __name__ == "__main__":
    sys.exit(main())

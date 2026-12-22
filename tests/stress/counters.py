"""Lost-update stress test for locked mode (spec M3).

    python3 tests/stress/counters.py                                       # release, 1M operations
    python3 tests/stress/counters.py --server build/tsan/coreshard-server  # the same under TSan

It starts coreshard-server (--mode=locked --threads 4 unless told otherwise), then 64 connections
run 1,000,000 operations between them, pipelined in batches of 1 to 32: INCR on 100 shared
counters, mixed with GET, SET, MGET, MSET, DEL, EXISTS, APPEND and DBSIZE on other keys, so
single-key, multi-key and whole-keyspace locks all contend. Worker processes drive the
connections, so the load isn't limited to one CPU by Python's global interpreter lock. Then:

  1. the counters sum to the number of successful INCRs: a lost update makes the sum smaller;
  2. no reply is an error, and every reply has the type its command returns;
  3. every connection sees each counter's INCR replies increase: one that goes down was lost;
  4. no MGET of an MSET's keys sees part of that MSET: in locked mode MSET is atomic;
  5. the server shuts down with exit code 0 on SIGTERM and prints no sanitizer report. Under the
     tsan preset, ThreadSanitizer prints every data race it sees and makes the exit code 66.

The server runs with detect_deadlocks=0 added to TSAN_OPTIONS (see server_env()).

Exit 0: every check passed. Exit 1: one failed. Exit 2: the server didn't start.
"""

from __future__ import annotations

import argparse
import multiprocessing
import os
import random
import signal
import socket
import subprocess
import sys
import tempfile
import time
from collections.abc import Sequence
from concurrent.futures import ProcessPoolExecutor
from concurrent.futures.process import BrokenProcessPool
from dataclasses import dataclass, field
from pathlib import Path
from typing import IO

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tests" / "diff"))  # for resp_client, in workers too

from resp_client import Command, Reply, RespClient  # noqa: E402

HOST = "127.0.0.1"
MISC_KEYS = 1000  # plain keys for the mixed operations; never INCRed, so never counters
GROUPS = 20  # MSET groups: each is GROUP_SIZE keys, always written together
GROUP_SIZE = 4
MAX_BATCH = 32
EXAMPLES = 5  # failures kept per kind, to print


def counter(i: int) -> bytes:
    return b"counter:%d" % i


def misc(i: int) -> bytes:
    return b"misc:%d" % i


def group_keys(g: int) -> list[bytes]:
    return [b"group:%d:%d" % (g, j) for j in range(GROUP_SIZE)]


@dataclass
class Expect:
    """What one command's reply must be, and what to learn from it."""

    kind: str  # the reply type its command returns: '+', ':', '$' or '*'
    command: Command
    counter: int | None = None  # INCR: which counter
    group: bool = False  # MGET of one MSET group: its values must all be equal


@dataclass
class Outcome:
    """One worker's results; the main process adds them up."""

    operations: int = 0
    incrs: int = 0  # INCRs that returned an integer
    group_reads: int = 0
    errors: list[str] = field(default_factory=list)  # error replies, and replies of the wrong type
    error_count: int = 0
    decreases: list[str] = field(default_factory=list)
    decrease_count: int = 0
    torn: list[str] = field(default_factory=list)
    torn_count: int = 0

    def merge(self, other: Outcome) -> None:
        self.operations += other.operations
        self.incrs += other.incrs
        self.group_reads += other.group_reads
        self.error_count += other.error_count
        self.decrease_count += other.decrease_count
        self.torn_count += other.torn_count
        for mine, theirs in (
            (self.errors, other.errors),
            (self.decreases, other.decreases),
            (self.torn, other.torn),
        ):
            mine.extend(theirs[: EXAMPLES - len(mine)])


class Connection:
    """One connection's command stream: its own seeded RNG, its own view of the counters."""

    def __init__(self, port: int, index: int, operations: int, seed: int, counters: int) -> None:
        self.client = RespClient(HOST, port, timeout=120)  # TSan can stall a reply for a while
        self.index = index
        self.remaining = operations
        self.rng = random.Random(seed * 1_000_003 + index)
        self.counters = counters
        self.last_seen = [0] * counters  # the highest value this connection's INCRs have returned
        self.writes = 0  # MSETs sent, for unique values

    def next_command(self) -> Expect:
        r = self.rng.random()
        rng = self.rng
        if r < 0.40:
            c = rng.randrange(self.counters)
            return Expect(":", [b"INCR", counter(c)], counter=c)
        if r < 0.50:
            key = counter(rng.randrange(self.counters)) if rng.random() < 0.5 else self.any_misc()
            return Expect("$", [b"GET", key])
        if r < 0.58:
            return Expect("+", [b"SET", self.any_misc(), b"v%d" % rng.randrange(1000)])
        if r < 0.65:
            keys = [self.any_key() for _ in range(rng.randint(2, 8))]
            return Expect("*", [b"MGET", *keys])
        if r < 0.73:
            self.writes += 1
            value = b"%02d:%08d" % (self.index, self.writes)  # one width: torn reads stay visible
            command = [b"MSET"]
            for key in group_keys(rng.randrange(GROUPS)):
                command += [key, value]
            return Expect("+", command)
        if r < 0.81:
            return Expect("*", [b"MGET", *group_keys(rng.randrange(GROUPS))], group=True)
        if r < 0.87:
            return Expect(":", [b"DEL", *(self.any_misc() for _ in range(rng.randint(1, 3)))])
        if r < 0.92:
            return Expect(":", [b"EXISTS", *(self.any_key() for _ in range(rng.randint(1, 4)))])
        if r < 0.97:
            return Expect(":", [b"APPEND", self.any_misc(), b"+"])
        return Expect(":", [b"DBSIZE"])

    def any_misc(self) -> bytes:
        return misc(self.rng.randrange(MISC_KEYS))

    def any_key(self) -> bytes:
        r = self.rng.random()
        if r < 0.4:
            return counter(self.rng.randrange(self.counters))
        if r < 0.8:
            return self.any_misc()
        return group_keys(self.rng.randrange(GROUPS))[self.rng.randrange(GROUP_SIZE)]

    def send_batch(self) -> list[Expect]:
        size = min(self.rng.randint(1, MAX_BATCH), self.remaining)
        batch = [self.next_command() for _ in range(size)]
        self.remaining -= size
        self.client.send([expect.command for expect in batch])
        return batch

    def check(self, expect: Expect, reply: Reply, outcome: Outcome) -> None:
        outcome.operations += 1
        if reply[0] != expect.kind:
            outcome.error_count += 1
            if len(outcome.errors) < EXAMPLES:
                outcome.errors.append(f"{short(expect.command)} -> {reply!r}")
            return
        if expect.counter is not None:
            outcome.incrs += 1
            if reply[1] <= self.last_seen[expect.counter]:
                outcome.decrease_count += 1
                if len(outcome.decreases) < EXAMPLES:
                    outcome.decreases.append(
                        f"connection {self.index}: INCR counter:{expect.counter} returned "
                        f"{reply[1]} after {self.last_seen[expect.counter]}"
                    )
            self.last_seen[expect.counter] = max(self.last_seen[expect.counter], reply[1])
        elif expect.group:
            outcome.group_reads += 1
            values = [value for _, value in reply[1]]
            if any(value != values[0] for value in values):
                outcome.torn_count += 1
                if len(outcome.torn) < EXAMPLES:
                    outcome.torn.append(f"{short(expect.command)} -> {values!r}")


def short(command: Command) -> str:
    text = " ".join(arg.decode(errors="replace") for arg in command)
    return text if len(text) <= 80 else text[:77] + "..."


def drive(
    port: int, indexes: Sequence[int], operations: Sequence[int], seed: int, counters: int
) -> Outcome:
    """A worker process: drives its connections round-robin. Each round sends one batch on every
    connection before reading any reply, so all of them have commands in flight at once."""
    outcome = Outcome()
    connections = [
        Connection(port, index, ops, seed, counters)
        for index, ops in zip(indexes, operations, strict=True)
    ]
    try:
        while active := [c for c in connections if c.remaining > 0]:
            batches = [(c, c.send_batch()) for c in active]
            for c, batch in batches:
                for expect in batch:
                    c.check(expect, c.client.read(), outcome)
    finally:
        for c in connections:
            c.client.close()
    return outcome


@dataclass
class Launched:
    process: subprocess.Popen[bytes]
    port: int
    log: IO[bytes]  # the server's stdout and stderr
    version: str


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind((HOST, 0))
        return probe.getsockname()[1]


def server_env() -> dict[str, str]:
    """The server's environment: this one, plus detect_deadlocks=0 for ThreadSanitizer.

    TSan's deadlock detector follows at most 64 mutexes held by one thread at a time. DBSIZE and
    FLUSHALL hold every stripe, 64 per thread, so with --threads 2 or more TSan stops the server
    with "CHECK failed: sanitizer_deadlock_detector.h". The option turns off only that detector;
    data races, what this test is for, are still reported. Lock order keeps its TSan check in the
    unit tests (StripedStoreThreads), whose stores have 64 stripes. Other builds ignore it.
    """
    env = dict(os.environ)
    env["TSAN_OPTIONS"] = f"{env.get('TSAN_OPTIONS', '')} detect_deadlocks=0".strip()
    return env


def launch(binary: Path, server_args: list[str], log: IO[bytes]) -> Launched:
    """Starts the server on a free port and waits for its listening line. Its output goes to `log`,
    a file rather than a pipe: nobody reads it until the end, and a full pipe would block it."""
    version = subprocess.run([binary, "--version"], capture_output=True, text=True, check=True)
    for _ in range(5):
        port = free_port()
        log.seek(0)
        log.truncate()
        process = subprocess.Popen(
            [binary, "--port", str(port), *server_args],
            stdout=log,
            stderr=subprocess.STDOUT,
            env=server_env(),
        )
        deadline = time.monotonic() + 30
        while process.poll() is None and time.monotonic() < deadline:
            log.seek(0)
            if f" listening on {HOST}:{port}\n".encode() in log.read():
                return Launched(process, port, log, version.stdout.strip())
            time.sleep(0.02)
        process.kill()
        process.wait()
        log.seek(0)
        output = log.read().decode(errors="replace")
        if "Address already in use" not in output:
            raise RuntimeError(f"{binary} didn't start:\n{output[-2000:]}")
    raise RuntimeError("no free port after 5 attempts")


def stop(server: Launched) -> tuple[int, str]:
    """SIGTERM, then the exit code and everything the server printed."""
    server.process.send_signal(signal.SIGTERM)
    try:
        code = server.process.wait(timeout=60)
    except subprocess.TimeoutExpired:
        server.process.kill()
        code = server.process.wait()
    server.log.seek(0)
    return code, server.log.read().decode(errors="replace")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--server",
        default="build/release/coreshard-server",
        help="the coreshard-server to test (relative: from the repository root)",
    )
    parser.add_argument("--mode", default="locked", help="passed to the server as --mode")
    parser.add_argument("--threads", type=int, default=4, help="passed to the server")
    parser.add_argument("--connections", type=int, default=64)
    parser.add_argument("--ops", type=int, default=1_000_000, help="operations in total")
    parser.add_argument("--counters", type=int, default=100)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument(
        "--workers",
        type=int,
        default=min(8, os.cpu_count() or 1),
        help="client processes sharing the connections (default: CPUs, at most 8)",
    )
    args = parser.parse_args(argv)
    binary = Path(args.server) if Path(args.server).is_absolute() else REPO_ROOT / args.server
    server_args = [f"--mode={args.mode}", "--threads", str(args.threads)]

    with tempfile.TemporaryFile() as log:
        try:
            server = launch(binary, server_args, log)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
            print(f"SETUP FAILED: {error}", file=sys.stderr)
            return 2
        return run(args, server, server_args)


def run(args: argparse.Namespace, server: Launched, server_args: list[str]) -> int:
    """Puts the load on a running server, stops it, and checks everything."""
    per_connection = [args.ops // args.connections] * args.connections
    for i in range(args.ops % args.connections):
        per_connection[i] += 1
    workers = max(1, min(args.workers, args.connections))
    print(f"server:  {server.version} {' '.join(server_args)}")
    print(
        f"load:    {args.connections} connections, {args.ops:,} operations, "
        f"{args.counters} counters, {workers} worker processes, seed {args.seed}"
    )

    total = Outcome()
    counted = -1
    failure = ""
    started = time.monotonic()
    try:
        # spawn: each worker starts clean, with no copy of this process's state or sockets.
        context = multiprocessing.get_context("spawn")
        with ProcessPoolExecutor(max_workers=workers, mp_context=context) as pool:
            futures = [
                pool.submit(
                    drive,
                    server.port,
                    list(range(w, args.connections, workers)),
                    per_connection[w::workers],
                    args.seed,
                    args.counters,
                )
                for w in range(workers)
            ]
            for future in futures:
                total.merge(future.result())
        with RespClient(HOST, server.port) as client:
            _, values = client.call(b"MGET", *(counter(i) for i in range(args.counters)))
        counted = sum(int(value) for _, value in values if value is not None)
    except (OSError, BrokenProcessPool) as error:  # a connection closed, timed out or was reset
        failure = f"{type(error).__name__}: {error}"
    finally:
        elapsed = time.monotonic() - started
        code, output = stop(server)

    rate = total.operations / elapsed if elapsed > 0 else 0.0
    print(f"done:    {total.operations:,} operations in {elapsed:.1f} s ({rate:,.0f}/s)")
    reports = [
        line for line in output.splitlines() if "Sanitizer" in line or "runtime error" in line
    ]
    checks = [
        (not failure, "every operation got a reply" + (f": {failure}" if failure else "")),
        (
            counted == total.incrs and total.incrs > 0,
            f"the counters sum to {counted:,}; {total.incrs:,} INCRs succeeded",
        ),
        (total.error_count == 0, f"{total.error_count:,} error or wrongly typed replies"),
        (total.decrease_count == 0, f"{total.decrease_count:,} INCR replies went down"),
        (
            total.torn_count == 0 and total.group_reads > 0,
            f"{total.torn_count:,} of {total.group_reads:,} MGETs saw part of an MSET",
        ),
        (
            code == 0 and not reports and "SIGTERM received, shutting down" in output,
            f"server exit code {code} after SIGTERM, {len(reports)} sanitizer report lines",
        ),
    ]
    for ok, text in checks:
        print(f"  {'ok  ' if ok else 'FAIL'}  {text}")
    for example in total.errors + total.decreases + total.torn + reports[:20]:
        print(f"    {example}")
    if all(ok for ok, _ in checks):
        print("PASS")
        return 0
    print("FAIL")
    return 1


if __name__ == "__main__":
    sys.exit(main())

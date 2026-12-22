"""Differential test: the same random command streams go to Redis and to coreshard, and every pair
of replies must match (spec M2).

    python3 tests/diff/difftest.py --seeds 0-199 --commands 5000      # 1M commands, one connection
    python3 tests/diff/difftest.py --concurrent 16 --commands 50000   # 16 connections x 50,000
    python3 tests/diff/difftest.py --redis-port 6379 --seeds 0-19     # a Redis already running (CI)
    python3 tests/diff/difftest.py --seeds 0-19 --threads 4           # M3: coreshard on 4 threads

It starts redis-server (--save '' --appendonly no) and coreshard-server on free ports, or uses the
Redis that --redis-port names, and FLUSHALLs both before each seed. Replies must be equal, with
three normalisations only: errors compare by their first word, TTL may differ by 1 s and PTTL by
1000 ms, and INFO is never compared.

On the first mismatch it prints both replies, minimises the stream (minimize.py), saves the repro
to tests/diff/repros/NNNN.txt and exits with 1. Exit 0: no mismatch. Exit 2: setup failed.
"""

from __future__ import annotations

import argparse
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path

import gen
import minimize
from resp_client import Command, Reply, RespClient

REPO_ROOT = Path(__file__).resolve().parents[2]
HOST = "127.0.0.1"
CLOSED = "closed"  # reply kind for a connection that closed or stalled instead of replying


def first_word(text: str) -> str:
    return text.split(" ", 1)[0]


def same(command: Command, expected: Reply, actual: Reply) -> bool:
    """The spec's comparison: equal replies, apart from three normalisations."""
    name = command[0].upper() if command else b""
    if name == b"INFO":
        return True
    if expected[0] == "-" or actual[0] == "-":
        return expected[0] == actual[0] and first_word(expected[1]) == first_word(actual[1])
    if name in (b"TTL", b"PTTL") and expected[0] == actual[0] == ":":
        a, b = expected[1], actual[1]
        if a >= 0 and b >= 0:  # -1 (no expiry) and -2 (no key) must still be equal
            return abs(a - b) <= (1 if name == b"TTL" else 1000)
    return expected == actual


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind((HOST, 0))
        return probe.getsockname()[1]


class Server:
    """A server already listening on HOST:port, such as CI's Redis service container."""

    def __init__(self, label: str, port: int) -> None:
        self.label, self.port = label, port
        self.version = self._version_from_info()

    def connect(self) -> RespClient:
        return RespClient(HOST, self.port)

    def ensure_running(self) -> None:
        with self.connect() as client:
            if client.call(b"PING") != ("+", b"PONG"):
                raise RuntimeError(f"{self.label} on port {self.port} doesn't answer PING")

    def stop(self) -> None:
        pass  # not ours to stop

    def _version_from_info(self) -> str:
        with self.connect() as client:
            kind, text = client.call(b"INFO", b"server")
        if kind == "$":
            for line in text.decode(errors="replace").splitlines():
                if "_version:" in line:
                    return line.strip()
        return "unknown version"


class ManagedServer(Server):
    """A server process this script starts on a free port, and starts again if it dies.

    argv(port) is its command line; it counts as started once its own output contains
    ready(port). Waiting for that line, rather than for any answer on the port, means another
    process that grabbed the same port can't be mistaken for it."""

    def __init__(self, label: str, argv: Callable[[int], list[str]], ready: Callable[[int], str]):
        self.label, self._argv, self._ready = label, argv, ready
        self._proc: subprocess.Popen[bytes] | None = None
        self.port = 0
        binary = argv(0)[0]
        version = subprocess.run([binary, "--version"], capture_output=True, text=True, check=False)
        self.version = version.stdout.strip() or "unknown version"
        self._start()

    def ensure_running(self) -> None:
        if self._proc is None or self._proc.poll() is not None:
            self._start()  # it died, probably on the last command: a fresh one, on a new port

    def stop(self) -> None:
        if self._proc is not None and self._proc.poll() is None:
            self._proc.terminate()
            try:
                self._proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self._proc.kill()
                self._proc.wait()

    def _start(self) -> None:
        for _ in range(5):
            port = free_port()
            log = tempfile.TemporaryFile()
            proc = subprocess.Popen(self._argv(port), stdout=log, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + 10
            while proc.poll() is None and time.monotonic() < deadline:
                log.seek(0)
                if self._ready(port).encode() in log.read():
                    self._proc, self.port = proc, port
                    return
                time.sleep(0.02)
            proc.kill()
            proc.wait()
            log.seek(0)
            output = log.read().decode(errors="replace")
            if "Address already in use" not in output:
                command = " ".join(self._argv(port))
                raise RuntimeError(f"{self.label} didn't start: {command}\n{output[-2000:]}")
        raise RuntimeError(f"{self.label}: no free port after 5 attempts")


def start_coreshard(binary: str, args: Sequence[str] = ()) -> ManagedServer:
    """coreshard-server on a free port; `args` are added to its command line (M3: --threads)."""
    return ManagedServer(
        "coreshard",
        lambda port: [binary, "--port", str(port), *args],
        lambda port: f" listening on {HOST}:{port}\n",  # main.cpp prints it once bound
    )


def start_redis(binary: str, workdir: str) -> ManagedServer:
    def argv(port: int) -> list[str]:
        return [binary, "--port", str(port), "--bind", HOST, "--save", "", "--appendonly", "no",
                "--dir", workdir, "--logfile", "", "--daemonize", "no"]  # fmt: skip

    return ManagedServer("redis", argv, lambda port: "Ready to accept connections")


@dataclass
class Mismatch:
    seed: int
    connection: int | None  # None in single-connection mode
    commands: list[Command]  # the stream up to and including the mismatching command
    expected: Reply
    actual: Reply


def read_reply(client: RespClient) -> Reply:
    try:
        return client.read()
    except (OSError, ValueError) as error:  # closed, reset, timed out, or not RESP at all
        return (CLOSED, str(error) or type(error).__name__)


def send_quietly(client: RespClient, batch: list[Command]) -> None:
    try:
        client.send(batch)
    except OSError:
        pass  # the read that follows reports the closed connection


def flushall(server: Server) -> None:
    with server.connect() as client:
        reply = client.call(b"FLUSHALL")
    if reply != ("+", b"OK"):
        raise RuntimeError(f"FLUSHALL on {server.label} replied {reply!r}")


def run_seed(oracle: Server, subject: Server, seed: int, count: int) -> Mismatch | None:
    """One connection: the seed's stream, in batches of 1 to 64, to both servers."""
    flushall(oracle)
    flushall(subject)
    sent: list[Command] = []
    with oracle.connect() as o, subject.connect() as s:
        for batch in gen.Generator(seed).batches(count):
            o.send(batch)
            send_quietly(s, batch)
            for command in batch:
                expected, actual = o.read(), read_reply(s)
                sent.append(command)
                if not same(command, expected, actual):
                    return Mismatch(seed, None, sent, expected, actual)
    return None


def run_concurrent(
    oracle: Server, subject: Server, seed: int, connections: int, count: int
) -> Mismatch | None:
    """connections streams with disjoint keys and no DBSIZE/FLUSHALL, so each connection's replies
    don't depend on the interleaving. Each round sends the next batch of 1 to 8 random connections
    before reading any reply, so several connections have commands in flight at once."""
    flushall(oracle)
    flushall(subject)
    rng = random.Random(seed)
    streams = [
        gen.Generator(seed * 1_000_003 + i, prefix=b"c%d:" % i, whole_keyspace=False).batches(count)
        for i in range(connections)
    ]
    histories: list[list[Command]] = [[] for _ in range(connections)]
    clients = [(oracle.connect(), subject.connect()) for _ in range(connections)]
    try:
        active = list(range(connections))
        while active:
            in_flight = []
            for i in rng.sample(active, rng.randint(1, min(8, len(active)))):
                batch = next(streams[i], None)
                if batch is None:
                    active.remove(i)
                    continue
                clients[i][0].send(batch)
                send_quietly(clients[i][1], batch)
                in_flight.append((i, batch))
            for i, batch in in_flight:
                o, s = clients[i]
                for command in batch:
                    expected, actual = o.read(), read_reply(s)
                    histories[i].append(command)
                    if not same(command, expected, actual):
                        return Mismatch(seed, i, histories[i], expected, actual)
        return None
    finally:
        for o, s in clients:
            o.close()
            s.close()


def replay(server: Server, commands: list[Command], mode: str) -> list[Reply]:
    """The server's replies to commands on a fresh keyspace (FLUSHALL, a new connection), sent in
    pipelines of up to 64 ("pipeline") or one at a time ("sequential")."""
    server.ensure_running()
    flushall(server)
    step = gen.MAX_BATCH if mode == "pipeline" else 1
    replies: list[Reply] = []
    with server.connect() as client:
        for start in range(0, len(commands), step):
            batch = commands[start : start + step]
            send_quietly(client, batch)
            for _ in batch:
                replies.append(read_reply(client))
                if replies[-1][0] == CLOSED:  # nothing more will come
                    return replies + [replies[-1]] * (len(commands) - len(replies))
    return replies


def first_mismatch(
    oracle: Server, subject: Server, commands: list[Command], mode: str
) -> int | None:
    expected = replay(oracle, commands, mode)
    if any(reply[0] == CLOSED for reply in expected):
        raise RuntimeError(f"{oracle.label} closed the connection during a replay")
    actual = replay(subject, commands, mode)
    for index, (command, e, a) in enumerate(zip(commands, expected, actual, strict=True)):
        if not same(command, e, a):
            return index
    return None


def short(value: object, limit: int = 300) -> str:
    text = repr(value)
    return text if len(text) <= limit else text[:limit] + f"... ({len(text):,} characters)"


def shrink(oracle: Server, subject: Server, mismatch: Mismatch, repro_dir: Path) -> None:
    """Minimises the mismatching stream and saves it as a repro."""
    commands = mismatch.commands
    for mode in minimize.MODES:
        if first_mismatch(oracle, subject, commands, mode) == len(commands) - 1:
            break
    else:
        print("NOT REPRODUCED: on a fresh keyspace, on one connection, that command matches.")
        return
    print(f"Minimising {len(commands):,} commands (replay: {mode})...", flush=True)

    def reproduces(candidate: list[Command]) -> bool:
        return first_mismatch(oracle, subject, candidate, mode) == len(candidate) - 1

    minimal = minimize.minimize(commands, reproduces)
    expected = replay(oracle, minimal, mode)
    actual = replay(subject, minimal, mode)
    where = "one connection" if mismatch.connection is None else f"connection {mismatch.connection}"
    notes = [
        f"{oracle.label}: {oracle.version}",
        f"{subject.label}: {subject.version}",
        f"found by seed {mismatch.seed} ({where}) at command {len(commands):,}; "
        f"minimised to {len(minimal)} command(s)",
    ]
    path = minimize.save_repro(repro_dir, minimal, expected, actual[-1], mode=mode, notes=notes)
    shown = path.relative_to(REPO_ROOT) if path.is_relative_to(REPO_ROOT) else path
    print(f"REPRO: {len(minimal)} command(s) in {shown}")
    for command, reply in list(zip(minimal, expected, strict=True))[:20]:
        print(f"  > {short(command)}\n  < {short(reply)}")
    print(f"  ! {short(actual[-1])}   <- {subject.label}")


def parse_seeds(text: str) -> list[int]:
    seeds: list[int] = []
    for part in text.split(","):
        low, _, high = part.partition("-")
        seeds += range(int(low), int(high or low) + 1)
    return seeds


def from_repo_root(path: str) -> Path:
    return Path(path) if Path(path).is_absolute() else REPO_ROOT / path


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--server",
        default="build/release/coreshard-server",
        help="the coreshard-server under test (relative: from the repository root)",
    )
    parser.add_argument(
        "--redis-server",
        default="redis-server",
        help="the redis-server to start as the oracle (default: from PATH)",
    )
    parser.add_argument(
        "--redis-port",
        type=int,
        help="use the Redis on 127.0.0.1:PORT instead (its data is flushed)",
    )
    parser.add_argument("--seeds", default="0", help="N, A-B, or a comma-separated list of them")
    parser.add_argument(
        "--commands",
        type=int,
        default=5000,
        help="commands per seed; with --concurrent, per connection",
    )
    parser.add_argument(
        "--concurrent",
        type=int,
        default=0,
        metavar="N",
        help="N connections with disjoint keys, their batches interleaved",
    )
    parser.add_argument("--mode", help="passed to coreshard-server, e.g. locked")
    parser.add_argument("--threads", type=int, help="passed to coreshard-server")
    parser.add_argument(
        "--repro-dir",
        default="tests/diff/repros",
        help="where minimised repros go (relative: from the repository root)",
    )
    args = parser.parse_args(argv)
    seeds = parse_seeds(args.seeds)
    extra = [] if args.mode is None else [f"--mode={args.mode}"]
    extra += [] if args.threads is None else ["--threads", str(args.threads)]

    workdir = tempfile.mkdtemp(prefix="difftest-")
    servers: list[Server] = []
    try:
        try:
            if args.redis_port:
                servers.append(Server("redis", args.redis_port))
            else:
                servers.append(start_redis(args.redis_server, workdir))
            servers.append(start_coreshard(str(from_repo_root(args.server)), extra))
        except (OSError, RuntimeError) as error:
            print(f"SETUP FAILED: {error}", file=sys.stderr)
            return 2
        oracle, subject = servers
        print(f"oracle:  {oracle.version}")
        print(f"subject: {subject.version} {' '.join(extra)}".rstrip())
        if args.concurrent:
            print(f"seeds {args.seeds}: {args.concurrent} connections x {args.commands:,} commands")
        else:
            print(f"seeds {args.seeds}: one connection, {args.commands:,} commands per seed")
        started, done = time.monotonic(), 0
        for n, seed in enumerate(seeds, 1):
            if args.concurrent:
                mismatch = run_concurrent(oracle, subject, seed, args.concurrent, args.commands)
                done += args.concurrent * args.commands
            else:
                mismatch = run_seed(oracle, subject, seed, args.commands)
                done += args.commands
            if mismatch is not None:
                where = "" if mismatch.connection is None else f", connection {mismatch.connection}"
                print(f"MISMATCH: seed {seed}{where}, command {len(mismatch.commands):,}")
                print(f"  command    {short(mismatch.commands[-1])}")
                print(f"  {oracle.label:<10} {short(mismatch.expected)}")
                print(f"  {subject.label:<10} {short(mismatch.actual)}", flush=True)
                shrink(oracle, subject, mismatch, from_repo_root(args.repro_dir))
                return 1
            if n % 10 == 0 or n == len(seeds):
                elapsed = time.monotonic() - started
                print(f"  {n}/{len(seeds)} seeds, {done:,} commands, {elapsed:.1f} s", flush=True)
        print(f"PASS: {done:,} commands, 0 mismatches")
        return 0
    finally:
        for server in reversed(servers):
            server.stop()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

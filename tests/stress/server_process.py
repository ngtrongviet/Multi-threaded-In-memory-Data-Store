"""Starting and stopping coreshard-server for the stress tests in this directory.

A stress test starts its own server, so it can check how the server ends: exit code 0 after
SIGTERM, and no report from a sanitizer (ThreadSanitizer prints data races and makes the exit code
66; LeakSanitizer prints leaks at exit and makes it 1).
"""

from __future__ import annotations

import argparse
import os
import signal
import socket
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import IO

REPO_ROOT = Path(__file__).resolve().parents[2]
HOST = "127.0.0.1"


def add_server_options(parser: argparse.ArgumentParser, mode: str, threads: int) -> None:
    """The options every stress test takes to choose and configure the server under test."""
    parser.add_argument(
        "--server",
        default="build/release/coreshard-server",
        help="the coreshard-server to test (relative: from the repository root)",
    )
    parser.add_argument("--mode", default=mode, help=f"passed to the server (default: {mode})")
    parser.add_argument(
        "--threads", type=int, default=threads, help=f"passed to the server (default: {threads})"
    )
    parser.add_argument(
        "--queue-capacity",
        type=int,
        help="sn mode: passed to the server; 8 is the spec's back-pressure test",
    )
    parser.add_argument(
        "--server-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="another argument for the server, e.g. --server-arg=--suppress-wakeups (with '=', "
        "since the value starts with a dash); repeat it for more",
    )


def server_args(args: argparse.Namespace) -> list[str]:
    extra = [f"--mode={args.mode}", "--threads", str(args.threads)]
    if args.queue_capacity is not None:
        extra += ["--queue-capacity", str(args.queue_capacity)]
    return extra + list(args.server_arg)


def binary(args: argparse.Namespace) -> Path:
    path = Path(args.server)
    return path if path.is_absolute() else REPO_ROOT / path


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

    TSan's deadlock detector follows at most 64 mutexes held by one thread at a time. In locked
    mode DBSIZE and FLUSHALL hold every stripe, 64 per thread, so with --threads 2 or more TSan
    stops the server with "CHECK failed: sanitizer_deadlock_detector.h". The option turns off only
    that detector; data races, what these tests are for, are still reported. Lock order keeps its
    TSan check in the unit tests (StripedStoreThreads), whose stores have 64 stripes. sn mode takes
    no lock on its data path, and builds without TSan ignore the variable.
    """
    env = dict(os.environ)
    env["TSAN_OPTIONS"] = f"{env.get('TSAN_OPTIONS', '')} detect_deadlocks=0".strip()
    return env


def launch(path: Path, extra_args: list[str], log: IO[bytes]) -> Launched:
    """Starts the server on a free port and waits for its listening line. Its output goes to `log`,
    a file rather than a pipe: nobody reads it until the end, and a full pipe would block it."""
    version = subprocess.run([path, "--version"], capture_output=True, text=True, check=True)
    for _ in range(5):
        port = free_port()
        log.seek(0)
        log.truncate()
        process = subprocess.Popen(
            [path, "--port", str(port), *extra_args],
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
            raise RuntimeError(f"{path} didn't start:\n{output[-2000:]}")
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


def sanitizer_reports(output: str) -> list[str]:
    """Lines in the server's output that come from a sanitizer: ThreadSanitizer, AddressSanitizer,
    LeakSanitizer, or UndefinedBehaviorSanitizer's "runtime error"."""
    return [line for line in output.splitlines() if "Sanitizer" in line or "runtime error" in line]


def clean_exit(code: int, output: str) -> tuple[bool, str]:
    """The last check of every stress test: a clean shutdown after SIGTERM, with nothing from a
    sanitizer. Returns whether it holds and a line describing it."""
    reports = sanitizer_reports(output)
    ok = code == 0 and not reports and "SIGTERM received, shutting down" in output
    return ok, f"server exit code {code} after SIGTERM, {len(reports)} sanitizer report lines"

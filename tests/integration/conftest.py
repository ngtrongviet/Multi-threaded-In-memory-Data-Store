"""Fixtures for the integration tests (spec M1).

Every test gets its own coreshard-server process on a free port. When the test ends, that
process must still be running, and it must then shut down cleanly on SIGTERM: exit code 0 and
its shutdown line. Under ASan a memory error or a leak makes the exit code non-zero, so the test
that ran the server fails and shows the sanitizer's report.

The binary under test is build/release/coreshard-server unless CORESHARD_SERVER names another,
e.g. CORESHARD_SERVER=build/asan/coreshard-server for the definition of done ("unit and
integration tests are green under the asan preset"). CORESHARD_SERVER_ARGS adds arguments to
every server the tests start, e.g. CORESHARD_SERVER_ARGS="--mode=locked --threads 4" for M3's
"re-run every suite with --mode=locked --threads 4".
"""

from __future__ import annotations

import os
import shlex
import signal
import socket
import subprocess
import sys
from collections.abc import Callable, Iterator
from dataclasses import dataclass
from pathlib import Path

import pytest
import redis

REPO_ROOT = Path(__file__).resolve().parents[2]
HOST = "127.0.0.1"  # the server listens on loopback only
# The differential test's modules (tests/diff), for test_difftest.py and test_diff_repros.py.
sys.path.insert(0, str(REPO_ROOT / "tests" / "diff"))


@dataclass(frozen=True)
class Server:
    host: str
    port: int
    process: subprocess.Popen[str]


def server_binary() -> Path:
    path = Path(os.environ.get("CORESHARD_SERVER", "build/release/coreshard-server"))
    return path if path.is_absolute() else REPO_ROOT / path


def server_args() -> list[str]:
    return shlex.split(os.environ.get("CORESHARD_SERVER_ARGS", ""))


def free_port() -> int:
    """A port that no socket is bound to right now.

    Another process could take it before the server binds it. The server then exits with
    "Address already in use", and start_server() tries another port.
    """
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind((HOST, 0))
        return probe.getsockname()[1]


def start_server(binary: Path) -> Server:
    for _ in range(5):
        port = free_port()
        # An argument list, not a shell command line: Popen's pid is then the server itself,
        # so the SIGTERM at the end reaches the server rather than a shell in between.
        process = subprocess.Popen(
            [str(binary), "--port", str(port), *server_args()],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert process.stdout is not None
        first_line = process.stdout.readline()  # returns once the server listens, or has exited
        if first_line.rstrip("\n").endswith(f" listening on {HOST}:{port}"):
            return Server(host=HOST, port=port, process=process)
        process.kill()  # normally a no-op: a server that failed to bind has already exited
        _, err = process.communicate()
        if "Address already in use" not in err:
            pytest.fail(f"{binary} didn't start: {first_line!r} {err!r}")
    pytest.fail("no free port after 5 attempts")


@pytest.fixture
def server() -> Iterator[Server]:
    binary = server_binary()
    if not binary.is_file():
        pytest.fail(f"{binary} doesn't exist: build it first (cmake --workflow --preset release)")
    running = start_server(binary)
    yield running
    process = running.process
    assert process.poll() is None, (
        f"the server died during the test (exit code {process.returncode})"
    )
    process.send_signal(signal.SIGTERM)
    # communicate() reads stdout to the end. Closing the pipe first would turn the server's
    # shutdown line into a write to a closed pipe, and SIGPIPE would end it with exit code 141.
    try:
        out, err = process.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()
        raise
    assert process.returncode == 0, f"exit code {process.returncode}; stderr:\n{err}"
    assert "SIGTERM received, shutting down" in out


@pytest.fixture
def make_client(server: Server) -> Iterator[Callable[[], redis.Redis]]:
    """Makes redis-py clients for this test's server, and closes them all when the test ends.

    protocol=2: redis-py 8 opens every connection with HELLO 3 (RESP3) unless told otherwise.
    coreshard speaks RESP2 only (spec), so HELLO is an unknown command to it; saying RESP2 here
    keeps the tests independent of how a given redis-py version handles that rejection.
    """
    made: list[redis.Redis] = []

    def make() -> redis.Redis:
        connection = redis.Redis(host=server.host, port=server.port, protocol=2, socket_timeout=10)
        made.append(connection)
        return connection

    yield make
    for connection in made:  # before the server fixture's teardown, which was set up first
        connection.close()


@pytest.fixture
def client(make_client: Callable[[], redis.Redis]) -> redis.Redis:
    return make_client()

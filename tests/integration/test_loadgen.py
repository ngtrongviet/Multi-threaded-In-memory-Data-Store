"""coreshard-loadgen against a real server process (spec M6 task 2): the preload sets every key,
and open-loop, closed-loop, MGET and Zipf runs complete every measured request without an error.

The binary is the one built next to the server under test (build/<preset>/tools/loadgen/), or
CORESHARD_LOADGEN. Latency and send lag aren't asserted: on a shared runner, under a sanitizer,
they measure the runner. The unit tests check the statistics and the validity rules.
"""

from __future__ import annotations

import json
import os
import signal
import subprocess
import time
from pathlib import Path

import pytest
from conftest import REPO_ROOT, Server, server_binary

EXIT_INVALID = 3  # a run that finished but fails a validity check (lag, CPU)


def loadgen_binary() -> Path:
    if "CORESHARD_LOADGEN" in os.environ:
        path = Path(os.environ["CORESHARD_LOADGEN"])
        return path if path.is_absolute() else REPO_ROOT / path
    return server_binary().parent / "tools/loadgen/coreshard-loadgen"


def run_loadgen(server: Server, tmp_path: Path, *args: str) -> tuple[int, dict]:
    binary = loadgen_binary()
    if not binary.is_file():
        pytest.fail(f"{binary} doesn't exist: build it first (cmake --workflow --preset release)")
    summary = tmp_path / "summary.json"
    done = subprocess.run(
        [str(binary), "--port", str(server.port), "--json", str(summary), *args],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert done.returncode in (0, EXIT_INVALID), done.stderr + done.stdout
    return done.returncode, json.loads(summary.read_text())


def test_preload_sets_every_key(server: Server, make_client, tmp_path: Path) -> None:
    _, summary = run_loadgen(
        server, tmp_path, "--preload", "--keys", "2000", "--threads", "2", "--connections", "2"
    )
    assert summary["mode"] == "preload"
    assert summary["completed"] == 2000
    assert summary["error_replies"] == 0
    client = make_client()
    assert client.dbsize() == 2000
    assert client.get("key:1") == b"x" * 64
    assert client.get("key:2000") == b"x" * 64
    assert client.get("key:2001") is None


def test_an_open_loop_run_completes_every_request_due_in_its_window(
    server: Server, tmp_path: Path
) -> None:
    run_loadgen(server, tmp_path, "--preload", "--keys", "2000")
    _, summary = run_loadgen(
        server,
        tmp_path,
        *("--keys", "2000", "--threads", "2", "--connections", "2", "--rate", "2000"),
        *("--warmup", "0.2", "--duration", "1"),
    )
    assert summary["mode"] == "open"
    assert summary["error_replies"] == 0
    assert summary["connection_errors"] == 0
    assert summary["unfinished"] == 0
    assert summary["completed"] == summary["scheduled"]
    # Poisson: 2,000 requests expected in the window, a standard deviation of about 45.
    assert abs(summary["throughput_rps"] - 2000) < 200
    assert summary["latency_us"]["count"] == summary["completed"]
    assert summary["send_lag_us"]["count"] == summary["scheduled"]
    # Timed from the send instead (memtier's clock, for the cross-check): the same requests, and
    # none slower, since each goes out at or after its intended time.
    from_send = summary["latency_from_send_us"]
    assert from_send["count"] == summary["completed"]
    for key in ("p50", "p99", "max"):
        assert from_send[key] <= summary["latency_us"][key], (key, from_send, summary["latency_us"])


def test_mget_and_zipf_runs_get_no_errors(server: Server, tmp_path: Path) -> None:
    run_loadgen(server, tmp_path, "--preload", "--keys", "2000")
    _, summary = run_loadgen(
        server,
        tmp_path,
        *("--keys", "2000", "--rate", "500", "--duration", "0.5"),
        *("--mix", "mget:100", "--mget-keys", "10", "--distribution", "zipf"),
    )
    assert summary["config"]["mix"]["mget"] == 100
    assert summary["config"]["distribution"] == "zipf"
    assert summary["completed"] > 0
    assert summary["error_replies"] == 0
    assert summary["unfinished"] == 0


def test_a_closed_loop_run_keeps_its_pipelines_full(server: Server, tmp_path: Path) -> None:
    run_loadgen(server, tmp_path, "--preload", "--keys", "2000")
    _, summary = run_loadgen(
        server,
        tmp_path,
        *("--keys", "2000", "--closed-loop", "--pipeline", "8", "--duration", "0.5"),
    )
    assert summary["mode"] == "closed"
    assert summary["offered_rps"] is None
    assert summary["completed"] > 100
    assert summary["error_replies"] == 0
    assert summary["unfinished"] == 0
    # Closed loop: a request's intended time is its send, so both clocks give the same numbers.
    from_send, latency = summary["latency_from_send_us"], summary["latency_us"]
    assert {key: latency[key] for key in from_send} == from_send


def test_a_zipf_theta_outside_its_range_is_refused(server: Server) -> None:
    done = subprocess.run(
        [str(loadgen_binary()), "--port", str(server.port), "--distribution", "zipf"]
        + ["--zipf-theta", "1.5", "--duration", "0.1"],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert done.returncode not in (0, EXIT_INVALID)
    assert "zipf-theta" in done.stderr + done.stdout


def test_a_server_stall_shows_up_in_open_loop_latency(server: Server, tmp_path: Path) -> None:
    """Coordinated omission, corrected: the server is frozen for 300 ms mid-run. Requests keep
    falling due on schedule meanwhile, and each is charged from its intended send time, so the
    stall shows up in the tail, not only in the few requests that were in flight when it began
    (all that a closed-loop client, which stops sending, would see). The same run timed from each
    send, as memtier times, shows exactly that: the stall stays in its maximum."""
    run_loadgen(server, tmp_path, "--preload", "--keys", "2000")
    summary_path = tmp_path / "stall.json"
    loadgen = subprocess.Popen(
        [str(loadgen_binary()), "--port", str(server.port), "--json", str(summary_path)]
        + ["--keys", "2000", "--threads", "1", "--connections", "4", "--rate", "2000"]
        + ["--duration", "2", "--drain", "10"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        time.sleep(0.7)
        server.process.send_signal(signal.SIGSTOP)
        time.sleep(0.3)
    finally:
        server.process.send_signal(signal.SIGCONT)
    out, _ = loadgen.communicate(timeout=60)
    assert loadgen.returncode in (0, EXIT_INVALID), out
    summary = json.loads(summary_path.read_text())
    assert summary["error_replies"] == 0
    assert summary["unfinished"] == 0
    latency = summary["latency_us"]
    # About 600 of the 4,000 requests fell due during the stall, so well over 1% waited for it.
    assert latency["max"] >= 250_000, latency
    assert latency["p99"] >= 100_000, latency
    # From the send, only the one request per connection sent before the server came back waited
    # out the stall; those queued behind it waited for room in the pipeline, which that clock
    # doesn't count.
    from_send = summary["latency_from_send_us"]
    assert from_send["max"] >= 250_000, from_send
    assert from_send["p99"] * 10 < latency["p99"], (from_send, latency)

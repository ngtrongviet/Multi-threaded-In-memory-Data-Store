#!/usr/bin/env python3
"""Spec §7's checks before a release, in one command: make release-check (about 20 minutes).

    make release-check                                  # every check, at full size
    python3 tests/release/release_check.py --quick      # each check small: a rehearsal, ~2 min

1. Stress: tests/stress as CI runs it, on the release build: lost updates in both modes, sn's
   invariants, and both again with rings of 8 messages.
2. Shutdown under load: SIGTERM while 16 connections pipeline commands, in both modes on 4
   threads, with the release and the asan build. The server must exit 0 within 10 s, say that it
   is shutting down, and print nothing from a sanitizer (under asan, LeakSanitizer checks the
   exit).
3. Difftest: 1,000,000 random commands (seeds 0-199, 5,000 each, over one connection) against
   Redis, in locked mode and in sn mode, each on 4 threads. A mismatch fails, and its minimised
   repro goes to tests/diff/repros/.
4. Fuzz: the RESP parser for 10 minutes from the committed corpus. New inputs go to a scratch
   directory, so the corpus doesn't change. A crash, a leak, a broken property or an input that
   takes longer than 10 s fails.

It builds the asan and fuzz presets first (make builds release). It writes
results/checks/<stamp>-release-<sha>/ (summary.json, and each check's log), fills
docs/TESTING.md's generated block "release-checks" and README.md's "readme-tests", and exits 1
if a check failed. A --quick run writes to build/release-check/ and leaves the docs alone. Needs
redis-server (the difftest's oracle) and Clang 18 with libFuzzer, as CI does.
"""

from __future__ import annotations

import argparse
import json
import re
import select
import shutil
import socket
import subprocess
import sys
import threading
import time
from dataclasses import asdict, dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tests/stress"))

import server_process  # noqa: E402  (tests/stress: starting and stopping the server)

TESTING = REPO_ROOT / "docs/TESTING.md"
README = REPO_ROOT / "README.md"
SCRATCH = REPO_ROOT / "build/release-check"
SHUTDOWN_LIMIT_S = 10.0
PYTHON = sys.executable


@dataclass
class Check:
    name: str
    passed: bool
    seconds: float
    detail: str  # one line, for the tables
    data: dict[str, Any] = field(default_factory=dict)


@dataclass
class Size:
    """How big each check is: the release's, or --quick's rehearsal."""

    seeds: str = "0-199"
    commands: int = 5000
    fuzz_seconds: int = 600
    load_seconds: float = 2.0


QUICK = Size(seeds="0-9", commands=1000, fuzz_seconds=30, load_seconds=1.0)


def logged(command: list[str], log: Path, timeout: float | None = None) -> tuple[int, str]:
    """Runs `command` from the repository root with its output in `log` (its folder is created if
    need be); the exit code and the output. A command that runs out of time counts as failed."""
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("w") as out:
        try:
            code = subprocess.run(
                command, cwd=REPO_ROOT, stdout=out, stderr=subprocess.STDOUT, timeout=timeout
            ).returncode
        except subprocess.TimeoutExpired:
            out.write(f"\nTIMEOUT after {timeout:g} s\n")
            code = -1
    return code, log.read_text(errors="replace")


def build(preset: str) -> Path:
    log = SCRATCH / f"build-{preset}.log"
    for step in (["cmake", "--preset", preset], ["cmake", "--build", "--preset", preset]):
        code, output = logged(step, log)
        if code != 0:
            tail = "\n".join(output.splitlines()[-20:])
            raise SystemExit(f"STOP: {' '.join(step)} failed (log: {log}):\n{tail}")
    return REPO_ROOT / "build" / preset


# ---------------------------------------------------------------------------------------------
# 1. Stress, as CI's stress step runs it.

STRESS = [
    ("counters.py", ["--mode", "locked"]),
    ("counters.py", ["--mode", "sn"]),
    ("invariants.py", []),
    ("counters.py", ["--mode", "sn", "--queue-capacity", "8"]),
    ("invariants.py", ["--queue-capacity", "8"]),
]


def check_stress(server: Path, logs: Path) -> Check:
    started, failed = time.monotonic(), []
    for n, (script, extra) in enumerate(STRESS, 1):
        command = [PYTHON, f"tests/stress/{script}", "--server", str(server), *extra]
        code, output = logged(command, logs / f"stress-{n}.log", timeout=1800)
        if code != 0 or output.splitlines()[-1:] != ["PASS"]:
            failed.append(f"{script} {' '.join(extra)}".strip())
    runs = len(STRESS)
    detail = (
        "lost updates (64 connections, 1M operations) in both modes; sn's invariants; "
        "both again with rings of 8 messages"
    )
    if failed:
        detail = f"{len(failed)} of {runs} runs failed: {'; '.join(failed)}"
    return Check("Stress", not failed, time.monotonic() - started, detail, {"runs": runs})


# ---------------------------------------------------------------------------------------------
# 2. Shutdown under load.


def pipeline_load(port: int, thread: int, stop: threading.Event, counts: list[int]) -> None:
    """Sends batches of 64 pipelined SETs and GETs, each followed by reading whatever replies
    arrive within 2 ms, until the server goes away or `stop` is set. So requests are always in
    flight, and in sn mode messages between shards too. counts[thread]: bytes of replies read."""
    batch = b"".join(
        b"*3\r\n$3\r\nSET\r\n$%d\r\n%b\r\n$5\r\nvalue\r\n*2\r\n$3\r\nGET\r\n$%d\r\n%b\r\n"
        % (len(key), key, len(key), key)
        for key in (f"load:{thread}:{i}".encode() for i in range(32))
    )
    try:
        with socket.create_connection((server_process.HOST, port), timeout=1) as conn:
            while not stop.is_set():
                conn.sendall(batch)
                wait = 0.002
                while select.select([conn], [], [], wait)[0]:
                    chunk = conn.recv(1 << 16)
                    if not chunk:
                        return  # the server closed the connection
                    counts[thread] += len(chunk)
                    wait = 0
    except OSError:
        return  # the server went away mid-send or mid-read, as it may at shutdown


def shutdown_under_load(server: Path, mode: str, load_s: float, log: Path) -> tuple[bool, str]:
    with log.open("w+b") as out:
        launched = server_process.launch(server, [f"--mode={mode}", "--threads", "4"], out)
        stop, counts = threading.Event(), [0] * 16
        clients = [
            threading.Thread(target=pipeline_load, args=(launched.port, i, stop, counts))
            for i in range(16)
        ]
        for client in clients:
            client.start()
        time.sleep(load_s)
        before = sum(counts)
        sent = time.monotonic()
        code, output = server_process.stop(launched)
        took = time.monotonic() - sent
        stop.set()
        for client in clients:
            client.join()
    clean, line = server_process.clean_exit(code, output)
    ok = clean and took <= SHUTDOWN_LIMIT_S and before > 0
    return ok, f"{mode}: {line}, {took * 1000:.0f} ms after {before:,} bytes of replies"


def check_shutdown(servers: dict[str, Path], load_s: float, logs: Path) -> Check:
    started, results = time.monotonic(), []
    for build_name, server in servers.items():
        for mode in ("locked", "sn"):
            log = logs / f"shutdown-{build_name}-{mode}.log"
            ok, line = shutdown_under_load(server, mode, load_s, log)
            results.append((build_name, mode, ok, line))
    failed = [f"{b} {line}" for b, _, ok, line in results if not ok]
    times = [int(m.group(1)) for *_, line in results if (m := re.search(r"(\d+) ms after", line))]
    detail = (
        f"SIGTERM during load from 16 connections, locked and sn on 4 threads, "
        f"{' and '.join(servers)} builds: exit 0 within {min(times)} to {max(times)} ms, "
        "no sanitizer report"
        if not failed and times
        else "; ".join(failed)
    )
    data = {
        "shutdowns": [{"build": b, "mode": m, "ok": ok, "line": line} for b, m, ok, line in results]
    }
    return Check("Shutdown under load", not failed, time.monotonic() - started, detail, data)


# ---------------------------------------------------------------------------------------------
# 3. Difftest against Redis.

PASS_LINE = re.compile(r"^PASS: ([\d,]+) commands, 0 mismatches$", re.M)
ORACLE_LINE = re.compile(r"^oracle:\s+(.*)$", re.M)


def check_difftest(server: Path, size: Size, logs: Path) -> Check:
    started, per_mode, oracle, failed = time.monotonic(), {}, "", []
    for mode in ("locked", "sn"):
        command = [
            PYTHON,
            "tests/diff/difftest.py",
            "--server",
            str(server),
            "--seeds",
            size.seeds,
            "--commands",
            str(size.commands),
            "--mode",
            mode,
            "--threads",
            "4",
        ]
        code, output = logged(command, logs / f"difftest-{mode}.log", timeout=7200)
        passed = PASS_LINE.search(output)
        if found := ORACLE_LINE.search(output):
            oracle = found.group(1).strip()
        if code == 0 and passed:
            per_mode[mode] = int(passed.group(1).replace(",", ""))
        else:
            mismatch = next((x for x in output.splitlines() if x.startswith("MISMATCH")), "")
            failed.append(f"{mode}: {mismatch or f'exit code {code}'}")
    version = re.search(r"v=(\d+\.\d+\.\d+)", oracle)
    redis = f"Redis {version.group(1)}" if version else "Redis"
    detail = (
        "; ".join(failed)
        if failed
        else f"{per_mode['locked']:,} commands in locked mode and {per_mode['sn']:,} in sn mode "
        f"(4 threads each) against {redis}, over one connection: 0 mismatches"
    )
    data = {"commands": per_mode, "oracle": oracle}
    return Check("Difftest", not failed, time.monotonic() - started, detail, data)


# ---------------------------------------------------------------------------------------------
# 4. Fuzzing the RESP parser.


def fuzz_stats(output: str) -> dict[str, int]:
    """libFuzzer's -print_final_stats=1 lines ("stat::number_of_executed_units: 2430540"), and
    its last coverage line's cov, ft and corpus size."""
    stats = {k: int(v) for k, v in re.findall(r"^stat::(\w+):\s*(\d+)$", output, re.M)}
    progress = re.findall(r"^#\d+\s+\S+\s+cov: (\d+) ft: (\d+) corp: (\d+)/", output, re.M)
    if progress:
        cov, ft, corpus = progress[-1]
        stats |= {"cov": int(cov), "ft": int(ft), "corpus": int(corpus)}
    return stats


def check_fuzz(build_dir: Path, seconds: int, logs: Path) -> Check:
    scratch = SCRATCH / "corpus-new"  # emptied first, so that every run starts from fuzz/corpus
    shutil.rmtree(scratch, ignore_errors=True)
    scratch.mkdir(parents=True)
    command = [
        str(build_dir / "fuzz/resp_parser_fuzz"),
        str(scratch),
        "fuzz/corpus",
        f"-max_total_time={seconds}",
        "-timeout=10",
        "-print_final_stats=1",
    ]
    started = time.monotonic()
    code, output = logged(command, logs / "fuzz.log", timeout=seconds + 600)
    took = time.monotonic() - started
    stats = fuzz_stats(output)
    runs = stats.get("number_of_executed_units", 0)
    minutes = f"{seconds / 60:g} minutes" if seconds >= 60 else f"{seconds} s"
    if code == 0 and runs:
        detail = (
            f"{minutes}: {runs:,} runs ({stats.get('average_exec_per_sec', 0):,}/s), "
            f"{stats.get('new_units_added', 0):,} new inputs, peak RSS "
            f"{stats.get('peak_rss_mb', 0):,} MB: no crash, leak or timeout"
        )
    else:
        found = next((x for x in output.splitlines() if "==ERROR" in x or "SUMMARY" in x), "")
        detail = f"exit code {code}: {found or 'see fuzz.log'}"
    data = {"seconds": seconds, "exit_code": code} | stats
    return Check("Fuzz", code == 0 and runs > 0, took, detail, data)


# ---------------------------------------------------------------------------------------------
# What the docs show.


def bugs_found(testing: str) -> int:
    """The rows of docs/TESTING.md's "Bugs found" table."""
    section = testing.split("\n## Bugs found\n", 1)[-1].split("\n## ", 1)[0]
    return len(re.findall(r"^\| \d+ \|", section, re.M))


def testing_block(run_id: str, commit: str, checks: list[Check]) -> str:
    verdict = (
        "every check passed"
        if all(c.passed for c in checks)
        else f"{sum(not c.passed for c in checks)} failed"
    )
    rows = [f"| {c.name} | {'passed' if c.passed else '**failed**'} | {c.detail} |" for c in checks]
    return (
        f"Run `{run_id}` (`make release-check` on commit `{commit}`): {verdict}.\n\n"
        "| Check | Result | What ran |\n| --- | --- | --- |\n" + "\n".join(rows)
    )


def readme_block(run_id: str, checks: list[Check], bugs: int) -> str:
    found = {c.name: c for c in checks}
    parts = []
    if (diff := found.get("Difftest")) and diff.passed:
        commands = diff.data["commands"]
        version = re.search(r"v=(\d+\.\d+\.\d+)", diff.data.get("oracle", ""))
        parts.append(
            f"{sum(commands.values()):,} random commands sent to coreshard and to Redis"
            f"{' ' + version.group(1) if version else ''} with no reply differing, "
            f"{commands['locked']:,} in each mode on 4 threads"
        )
    if (fuzz := found.get("Fuzz")) and fuzz.passed:
        parts.append(
            f"the RESP parser fuzzed for {fuzz.data['seconds'] / 60:g} minutes "
            f"({fuzz.data.get('number_of_executed_units', 0):,} runs) with no crash"
        )
    if all(found[n].passed for n in ("Stress", "Shutdown under load") if n in found):
        parts.append("the stress suite and a SIGTERM during load, in both modes, all clean")
    failed = [c.name for c in checks if not c.passed]
    head = (
        f"Before v1.0, `make release-check` (run `{run_id}`): " + "; ".join(parts) + "."
        if not failed
        else f"`make release-check` (run `{run_id}`) failed: {', '.join(failed)}."
    )
    return (
        f"{head} Bugs found so far: {bugs}, each logged in "
        "[`docs/TESTING.md`](docs/TESTING.md) with its minimised repro, cause and fix."
    )


def replace_block(text: str, name: str, body: str) -> tuple[str, bool]:
    """As bench/plot.py's: the text between <!-- generated:NAME --> and its closing marker."""
    pattern = re.compile(
        rf"(<!-- generated:{re.escape(name)} -->\n).*?(<!-- /generated:{re.escape(name)} -->)", re.S
    )
    if not pattern.search(text):
        return text, False
    return pattern.sub(lambda m: m.group(1) + body.rstrip() + "\n" + m.group(2), text), True


def git(*args: str) -> str:
    return subprocess.run(
        ["git", *args], cwd=REPO_ROOT, capture_output=True, text=True, check=True
    ).stdout.strip()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--quick", action="store_true", help="every check small: a rehearsal")
    parser.add_argument("--only", nargs="+", choices=["stress", "shutdown", "difftest", "fuzz"])
    args = parser.parse_args()
    size = QUICK if args.quick else Size()
    commit = git("rev-parse", "--short=7", "HEAD")
    dirty = bool(git("status", "--porcelain", "--untracked-files=no"))
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    run_id = f"{stamp}-release-{commit}"
    out = (SCRATCH / run_id) if args.quick else (REPO_ROOT / "results/checks" / run_id)
    wanted = set(args.only or ["stress", "shutdown", "difftest", "fuzz"])

    release = REPO_ROOT / "build/release/coreshard-server"
    if not release.exists():
        raise SystemExit("STOP: no build/release/coreshard-server (make build)")
    print(f"release checks: run {run_id}{' (quick)' if args.quick else ''}", flush=True)
    asan = build("asan") / "coreshard-server" if "shutdown" in wanted else None
    fuzz_dir = build("fuzz") if "fuzz" in wanted else None
    out.mkdir(parents=True)  # after the builds: a build that fails leaves no empty run folder

    checks: list[Check] = []
    steps = [
        ("stress", lambda: check_stress(release, out)),
        (
            "shutdown",
            lambda: check_shutdown({"release": release, "asan": asan}, size.load_seconds, out),
        ),
        ("difftest", lambda: check_difftest(release, size, out)),
        ("fuzz", lambda: check_fuzz(fuzz_dir, size.fuzz_seconds, out)),
    ]
    for name, step in steps:
        if name not in wanted:
            continue
        print(f"  {name} ...", end="", flush=True)
        check = step()
        checks.append(check)
        print(f" {'passed' if check.passed else 'FAILED'} ({check.seconds:.0f} s): {check.detail}")

    summary = {
        "run": run_id,
        "commit": git("rev-parse", "HEAD"),
        "dirty": dirty,
        "quick": args.quick,
        "passed": all(c.passed for c in checks),
        "checks": [asdict(c) for c in checks],
        "versions": {
            name: subprocess.run(command, capture_output=True, text=True).stdout.strip()
            for name, command in (
                ("coreshard-server", [str(release), "--version"]),
                ("redis-server", ["redis-server", "--version"]),
                ("python", [PYTHON, "--version"]),
            )
        },
    }
    (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    testing = testing_block(run_id, commit, checks)
    print(f"\n{testing}\n\nwrote {out.relative_to(REPO_ROOT)}")
    if not args.quick and not args.only:
        bugs = bugs_found(TESTING.read_text())
        for path, name, body in (
            (TESTING, "release-checks", testing),
            (README, "readme-tests", readme_block(run_id, checks, bugs)),
        ):
            text, found = replace_block(path.read_text(), name, body)
            if found:
                path.write_text(text)
                print(f"updated {path.relative_to(REPO_ROOT)}")
            else:
                print(f"{path.relative_to(REPO_ROOT)} has no block {name!r}")
    return 0 if summary["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())

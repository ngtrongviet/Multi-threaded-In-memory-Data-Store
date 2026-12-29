#!/usr/bin/env python3
"""Where coreshard's CPU time goes under the headline load (spec M7 tasks 1 and 2).

    python3 bench/profiling.py                         # make profile: about 3 minutes
    python3 bench/profiling.py --system coreshard-sn --seconds 30 --strace-seconds 20

Starts the headline point of bench/matrix.yaml (coreshard sn on 4 cores, workload B, uniform
keys, memtier with pipeline depth 16), pinned and preloaded exactly as bench/run_matrix.py does,
and drives it twice with memtier:

1. After a 10 s warm-up, `perf record -F 999 -e cpu-clock -g -p <pid> -- sleep 30` samples every
   server thread (spec M7 task 1). FlameGraph's stackcollapse-perf.pl folds the samples into
   perf.folded.gz, which bench/plot.py turns into results/figures/F6_flame.svg.
2. `strace -c -f -p <pid>` stays attached for a whole memtier run (spec M7 task 2): its count of
   each system call over memtier's count of requests gives syscalls per request. strace stops
   the server at every call, so throughput drops while it is attached; the counts per request
   are what this run is for.

Everything goes to results/raw/<stamp>-profile-<sha>/: run.json, the command lines, the logs,
perf.folded.gz, strace.txt and profile.json, the summary that bench/plot.py writes into
docs/OPTIMISATIONS.md. perf.data itself stays in build/profile/: too big for git.

Needs perf built for the WSL2 kernel (spec §9 step 4), FlameGraph (~/tools/FlameGraph, or set
FLAMEGRAPH_DIR), strace and memtier, and three kernel settings, which reset when WSL restarts:
kernel.perf_event_paranoid at most 1 and kernel.kptr_restrict 0, so perf samples the kernel and
names its functions, and kernel.yama.ptrace_scope 0 (where it exists), so strace may attach.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime as dt
import gzip
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time
from collections import Counter
from collections.abc import Iterable
from pathlib import Path
from typing import Any

import run_matrix as rm

REPO_ROOT = rm.REPO_ROOT
HEADLINE = {
    "cores": 4,
    "tool": "memtier",
    "workload": "B",
    "distribution": "uniform",
    "pipeline": 16,
}
FREQUENCY_HZ = 999  # spec M7 task 1: an odd rate, so sampling doesn't fall into step with timers
MARGIN_S = 2.0  # memtier runs this long before perf starts and after it stops
KERNEL_SETTINGS = {
    # path under /proc/sys -> (highest acceptable value, the setting's sysctl name)
    "kernel/perf_event_paranoid": (1, "kernel.perf_event_paranoid=1"),
    "kernel/kptr_restrict": (0, "kernel.kptr_restrict=0"),
    "kernel/yama/ptrace_scope": (0, "kernel.yama.ptrace_scope=0"),
}

# ---------------------------------------------------------------------------------------------
# Reading the folded stacks: one line per distinct stack, "root;caller;...;leaf count". With
# stackcollapse-perf.pl --kernel, kernel functions end in "_[k]". The count is the sum of the
# stack's sample periods, not of its samples: for cpu-clock, the nanoseconds since each sample's
# previous one (about 1,001,001 at 999 Hz), so the counts are CPU time in ns.

KERNEL_SUFFIX = "_[k]"
SYSCALL_FRAME = re.compile(r"^__(?:x64|ia32|arm64)_sys_(\w+)$")
# Where a sample spent its time outside system calls, by the first frame that matches, from the
# leaf towards the root. Order matters: memcpy called from the parser counts as memcpy.
USER_AREAS = [
    (
        "malloc / free",
        re.compile(r"malloc|_int_free|^free$|^cfree|operator new|operator delete"),
    ),
    ("memcpy / memmove", re.compile(r"memcpy|memmove|memset")),
    ("RESP parser", re.compile(r"coreshard::resp::Parser")),
    ("RESP writer", re.compile(r"coreshard::resp::write")),
    ("hash table and expiry", re.compile(r"coreshard::store::")),
    ("routing (xxh3)", re.compile(r"coreshard::cmd::shard_of|XXH3|XXH_|xxh3", re.I)),
    (
        "messages (rings, outbox)",
        re.compile(r"coreshard::msg::|ShardDispatcher::(?:handle|send_request)"),
    ),
    ("commands", re.compile(r"coreshard::cmd::")),
    ("connections and event loop", re.compile(r"coreshard::server::")),
]


def strip_kernel(frame: str) -> tuple[str, bool]:
    if frame.endswith(KERNEL_SUFFIX):
        return frame[: -len(KERNEL_SUFFIX)], True
    return frame, False


def area_of(frames: list[str]) -> str:
    """Which part of the work one stack (root first) belongs to: the outermost system call it is
    inside, else the kernel, else the first user-space area that matches from the leaf up."""
    names = [strip_kernel(f) for f in frames]
    for name, kernel in names:
        match = SYSCALL_FRAME.match(name) if kernel else None
        if match:
            call = match.group(1)
            if call in ("write", "read") and any(n.startswith("eventfd_") for n, _ in names):
                return f"syscall {call} (eventfd)"
            return f"syscall {call}"
    if any(kernel for _, kernel in names):
        return "kernel, outside system calls"
    for name, _ in reversed(names):
        for area, pattern in USER_AREAS:
            if pattern.search(name):
                return area
    return "other user space"


# Parts of a C++ name whose brackets are not arguments or template parameters.
UNBRACKETED = re.compile(
    r"\(anonymous namespace\)|operator(?:<=>|<<=|>>=|<<|>>|<=|>=|->\*|->|\(\)|\[\]|<|>)"
)


def short_name(frame: str) -> str:
    """A C++ frame without its arguments, so overloads and templates add up under one name."""
    name, kernel = strip_kernel(frame)
    kept: list[str] = []

    def hide(match: re.Match[str]) -> str:  # a placeholder no symbol contains
        kept.append(match.group(0))
        return f"\0{len(kept) - 1}\0"

    depth, out = 0, []
    for char in UNBRACKETED.sub(hide, name):
        if char in "(<":
            depth += 1
        elif char in ")>" and depth > 0:
            depth -= 1
        elif depth == 0:
            out.append(char)
    short = re.sub(r"\0(\d+)\0", lambda m: kept[int(m.group(1))], "".join(out)).strip() or name
    return f"{short} [kernel]" if kernel else short


@dataclasses.dataclass
class FoldedSummary:
    cpu_ns: int = 0  # the counts' sum: CPU time (see above)
    areas: Counter[str] = dataclasses.field(default_factory=Counter)
    self_time: Counter[str] = dataclasses.field(default_factory=Counter)
    inclusive: Counter[str] = dataclasses.field(default_factory=Counter)  # coreshard frames only

    def add(self, line: str) -> None:
        stack, _, count_text = line.rstrip("\n").rpartition(" ")
        if not stack or not count_text.isdigit():
            return
        count = int(count_text)
        frames = stack.split(";")[1:]  # the first is the process name
        if not frames:
            return
        self.cpu_ns += count
        self.areas[area_of(frames)] += count
        self.self_time[short_name(frames[-1])] += count
        for name in {short_name(f) for f in frames if "coreshard::" in f}:
            self.inclusive[name] += count


def summarize_folded(lines: Iterable[str]) -> FoldedSummary:
    summary = FoldedSummary()
    for line in lines:
        summary.add(line)
    return summary


# ---------------------------------------------------------------------------------------------
# Reading strace -c's table, by the columns its header line sets out (numbers are right-aligned
# under their heading; the errors column is blank when a call never failed).

STRACE_COLUMNS = ("% time", "seconds", "usecs/call", "calls", "errors", "syscall")


def parse_strace_summary(text: str) -> dict[str, Any]:
    lines = text.splitlines()
    header = next((i for i, line in enumerate(lines) if line.lstrip().startswith("% time")), None)
    if header is None:
        raise ValueError("no strace -c table (no '% time' header)")
    head = lines[header]
    ends = {name: head.index(name) + len(name) for name in STRACE_COLUMNS[:-1]}
    name_start = head.index("syscall")
    starts = {}
    previous_end = 0
    for name in STRACE_COLUMNS[:-1]:
        starts[name] = previous_end
        previous_end = ends[name]

    def cell(line: str, name: str) -> str:
        return line[starts[name] : ends[name]].strip()

    calls: list[dict[str, Any]] = []
    total: dict[str, Any] | None = None
    for line in lines[header + 1 :]:
        if not line.strip() or set(line.strip()) <= {"-", " "}:
            continue
        name = line[name_start:].strip()
        row = {
            "name": name,
            "time_pct": float(cell(line, "% time") or 0),
            "seconds": float(cell(line, "seconds") or 0),
            "calls": int(cell(line, "calls") or 0),
            "errors": int(cell(line, "errors") or 0),
        }
        if name == "total":
            total = row
        else:
            calls.append(row)
    if total is None:
        total = {
            "name": "total",
            "time_pct": 100.0,
            "seconds": sum(c["seconds"] for c in calls),
            "calls": sum(c["calls"] for c in calls),
            "errors": sum(c["errors"] for c in calls),
        }
    return {"calls": calls, "total": total}


# ---------------------------------------------------------------------------------------------
# The run.


def check_kernel_settings() -> list[str]:
    """The sysctl settings perf and strace need, as `name=value` for the ones that are off."""
    wrong = []
    for path, (highest, setting) in KERNEL_SETTINGS.items():
        file = Path("/proc/sys") / path
        if not file.exists():
            continue  # no Yama in this kernel: nothing restricts ptrace
        if int(file.read_text().split()[0]) > highest:
            wrong.append(setting)
    return wrong


def flamegraph_dir() -> Path:
    return Path(os.environ.get("FLAMEGRAPH_DIR", Path.home() / "tools/FlameGraph")).expanduser()


def headline_point(settings: rm.Settings, system: str) -> rm.Point:
    for point in settings.points:
        if all(getattr(point, k) == v for k, v in HEADLINE.items()) and point.peak is None:
            if point.system == "coreshard-sn":
                return dataclasses.replace(point, system=system)
    sys.exit("STOP: bench/matrix.yaml's profile 'all' has no headline point (sn, 4 cores, B)")


def wait_for_tracer(pid: int, tracer: int, seconds: float = 15.0) -> bool:
    """True once every thread of `pid` is traced by `tracer` (strace has attached to all)."""
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        tracers = []
        for status in Path(f"/proc/{pid}/task").glob("*/status"):
            try:
                text = status.read_text()
            except OSError:
                continue
            match = re.search(r"^TracerPid:\s+(\d+)", text, re.M)
            tracers.append(int(match.group(1)) if match else 0)
        if tracers and all(t == tracer for t in tracers):
            return True
        time.sleep(0.1)
    return False


def fold(perf: str, perf_data: Path, collapse: Path, out: Path, log: Path) -> FoldedSummary:
    """perf script | stackcollapse-perf.pl --kernel, written to `out` (gzip) and summarised."""
    summary = FoldedSummary()
    with log.open("ab") as err, gzip.open(out, "wt", encoding="utf-8") as folded:
        script = subprocess.Popen(
            # --no-inline: name each frame by its function alone; unwinding inlined calls with
            # addr2line can take minutes and adds nothing that the flame graph needs.
            [perf, "script", "--no-inline", "-i", str(perf_data)],
            stdout=subprocess.PIPE,
            stderr=err,
        )
        assert script.stdout is not None
        collapsed = subprocess.Popen(
            ["perl", str(collapse), "--kernel"],
            stdin=script.stdout,
            stdout=subprocess.PIPE,
            stderr=err,
            text=True,
        )
        script.stdout.close()  # collapse holds the pipe now: perf gets SIGPIPE if it exits
        assert collapsed.stdout is not None
        for line in collapsed.stdout:
            folded.write(line)
            summary.add(line)
        if collapsed.wait() != 0 or script.wait() != 0:
            raise RuntimeError(f"perf script or stackcollapse-perf.pl failed: see {log}")
    return summary


def ranked(counter: Counter[str], total: int, limit: int) -> list[list[Any]]:
    return [
        [name, n, round(100.0 * n / max(total, 1), 2)] for name, n in counter.most_common(limit)
    ]


def check_tools(args: argparse.Namespace, collapse: Path) -> None:
    needed = {
        str(args.server): Path(args.server).is_file(),
        str(args.loadgen): Path(args.loadgen).is_file(),
        args.memtier: shutil.which(args.memtier) is not None,
        args.perf: shutil.which(args.perf) is not None,
        "strace": shutil.which("strace") is not None,
        "perl": shutil.which("perl") is not None,
        "taskset": shutil.which("taskset") is not None,
        str(collapse): collapse.is_file(),
    }
    missing = [name for name, ok in needed.items() if not ok]
    if missing:
        sys.exit(f"STOP: missing {', '.join(missing)} (for FlameGraph, set FLAMEGRAPH_DIR)")
    wrong = check_kernel_settings()
    if wrong:
        sys.exit(
            "STOP: perf and strace need these kernel settings first (they reset when WSL "
            f"restarts):\n  sudo sysctl -q -e -w {' '.join(wrong)}"
        )


@dataclasses.dataclass
class Context:
    settings: rm.Settings
    args: argparse.Namespace
    point: rm.Point
    run_dir: Path
    perf_data: Path
    spare: list[int]  # CPUs for perf and strace: the ones the benchmark leaves free


def record_perf(ctx: Context, sut: rm.SystemUnderTest, profile: dict[str, Any]) -> list[str]:
    """memtier for perf's window plus a margin on each side, perf in the middle."""
    args, run_dir = ctx.args, ctx.run_dir
    pid, endpoint = sut.processes[0].pid, sut.endpoints[0]
    seconds = args.seconds + 2 * MARGIN_S
    load = rm.memtier_command(
        ctx.settings,
        args,
        ctx.point,
        endpoint,
        1,
        seconds,
        run_dir / "memtier-perf.json",
    )
    record = [*rm.taskset(ctx.spare), args.perf, "record", "-F", str(FREQUENCY_HZ)]
    record += ["-e", "cpu-clock", "-g", "-p", str(pid), "-o", str(ctx.perf_data)]
    record += ["--", "sleep", f"{args.seconds:g}"]
    rm.write_commands(run_dir, "perf load", [load])
    rm.write_commands(run_dir, "perf", [record])
    with (run_dir / "memtier-perf.log").open("wb") as out:
        memtier = subprocess.Popen(load, stdout=out, stderr=subprocess.STDOUT)
    time.sleep(MARGIN_S)
    before = rm.thread_ticks(pid)
    started = time.monotonic()
    with (run_dir / "perf.log").open("wb") as out:
        recorded = subprocess.run(
            record,
            stdout=out,
            stderr=subprocess.STDOUT,
            timeout=args.seconds + 120,
            check=False,
        )
    busy = rm.busy_fractions(before, rm.thread_ticks(pid), time.monotonic() - started)
    code = memtier.wait(timeout=seconds + 120)
    problems = []
    if recorded.returncode != 0:
        problems.append(f"perf record exited with code {recorded.returncode} (see perf.log)")
    if code != 0:
        problems.append(f"memtier exited with code {code} while perf recorded")
    totals = rm.parse_memtier(run_dir / "memtier-perf.json")
    if totals["errors"]:
        problems.append(f"memtier counted {totals['errors']} errors while perf recorded")
    profile["throughput_rps"] = totals["ops_per_sec"]
    profile["server_cpu"] = {k: v for k, v in busy.items() if v > 0.01}
    return problems


def count_syscalls(ctx: Context, sut: rm.SystemUnderTest, profile: dict[str, Any]) -> list[str]:
    """strace -c attached for one whole memtier run: calls per request."""
    args, run_dir = ctx.args, ctx.run_dir
    pid, endpoint = sut.processes[0].pid, sut.endpoints[0]
    trace = [*rm.taskset(ctx.spare), "strace", "-c", "-f", "-p", str(pid)]
    trace += ["-o", str(run_dir / "strace.txt")]
    rm.write_commands(run_dir, "strace", [trace])
    problems = []
    with (run_dir / "strace.log").open("wb") as out:
        tracer = subprocess.Popen(trace, stdout=out, stderr=subprocess.STDOUT)
    try:
        if not wait_for_tracer(pid, tracer.pid):
            return ["strace didn't attach to every server thread (see strace.log)"]
        load = rm.memtier_command(
            ctx.settings,
            args,
            ctx.point,
            endpoint,
            1,
            args.strace_seconds,
            run_dir / "memtier-strace.json",
        )
        rm.write_commands(run_dir, "strace load", [load])
        codes, _ = rm.run_sampled(
            [load], [run_dir / "memtier-strace.log"], args.strace_seconds + 120
        )
        if any(codes):
            problems.append(f"memtier exited with codes {codes} under strace")
    finally:
        tracer.send_signal(signal.SIGINT)  # strace detaches and writes its table
        tracer.wait(timeout=60)
    traced = rm.parse_memtier(run_dir / "memtier-strace.json")
    if traced["errors"]:
        problems.append(f"memtier counted {traced['errors']} errors under strace")
    requests = traced["count"]
    if requests <= 0:
        return [*problems, "memtier counted no requests under strace"]
    table = parse_strace_summary((run_dir / "strace.txt").read_text())
    profile["strace"] = {
        "requests": requests,
        "throughput_rps": traced["ops_per_sec"],
        "total_calls": table["total"]["calls"],
        "per_request": table["total"]["calls"] / requests,
        "calls": [
            {**c, "per_request": c["calls"] / requests}
            for c in sorted(table["calls"], key=lambda c: -c["calls"])
        ],
    }
    return problems


def run_profile(args: argparse.Namespace) -> int:
    settings = rm.load_settings("all", args.matrix, args.workloads)
    if args.system not in settings.systems or settings.systems[args.system]["kind"] != "coreshard":
        sys.exit(f"STOP: {args.system!r} isn't a coreshard system of bench/matrix.yaml")
    point = headline_point(settings, args.system)
    collapse = flamegraph_dir() / "stackcollapse-perf.pl"
    check_tools(args, collapse)
    usable = os.sched_getaffinity(0)
    server_cpus = settings.server_cpus[point.cores]
    if not (set(server_cpus) | set(settings.client_cpus)) <= usable:
        sys.exit(f"STOP: bench/matrix.yaml's CPUs aren't all usable here ({sorted(usable)})")
    spare = sorted(usable - set(server_cpus) - set(settings.client_cpus)) or sorted(usable)

    sha = rm.capture(["git", "-C", str(REPO_ROOT), "rev-parse", "--short=7", "HEAD"])
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = (args.out / f"{stamp}-profile-{sha}").resolve()
    run_dir.mkdir(parents=True)
    perf_data = (REPO_ROOT / "build/profile" / f"{run_dir.name}.perf.data").resolve()
    perf_data.parent.mkdir(parents=True, exist_ok=True)
    environment = rm.environment(args)
    environment["versions"]["perf"] = rm.capture([args.perf, "--version"])
    environment["versions"]["strace"] = rm.capture(["strace", "-V"]).splitlines()[0]
    environment["flamegraph"] = rm.capture(["git", "-C", str(flamegraph_dir()), "log", "-1"])
    manifest = {
        "profile": "profile",
        "command": shlex.join([sys.executable, *sys.argv]),
        "started": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
        "point": dataclasses.asdict(point) | {"id": point.id},
        "settings": {
            "frequency_hz": FREQUENCY_HZ,
            "perf_seconds": args.seconds,
            "strace_seconds": args.strace_seconds,
            "warmup_s": settings.timing["warmup_s"],
            "data": settings.data,
            "server_cpus": server_cpus,
            "client_cpus": settings.client_cpus,
            "tool_cpus": spare,
            "systems": {args.system: settings.systems[args.system]},
            "workloads": {point.workload: settings.workloads[point.workload]},
        },
        "environment": environment,
    }
    (run_dir / "run.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"run directory: {run_dir}", flush=True)
    ctx = Context(settings, args, point, run_dir, perf_data, spare)

    profile: dict[str, Any] = {
        "run": run_dir.name,
        "point": point.id,
        "system": args.system,
        "cores": point.cores,
        "perf_seconds": args.seconds,
    }
    problems: list[str] = []
    sut = rm.start_system(settings, args, point, run_dir)
    rm.write_commands(run_dir, "server", sut.commands)
    try:
        problems += rm.preload(settings, args, sut, run_dir)
        warmup = float(settings.timing["warmup_s"])
        warm = rm.memtier_command(
            settings, args, point, sut.endpoints[0], 1, warmup, run_dir / "warmup.json"
        )
        if not problems:
            rm.write_commands(run_dir, "warm-up", [warm])
            codes, _ = rm.run_sampled([warm], [run_dir / "warmup.log"], warmup + 120)
            if any(codes):
                problems.append(f"the memtier warm-up exited with codes {codes}")
        if not problems:
            print(f"perf: {args.seconds:g} s at {FREQUENCY_HZ} Hz ...", flush=True)
            problems += record_perf(ctx, sut, profile)
        if not problems:
            print(f"strace: {args.strace_seconds:g} s ...", flush=True)
            problems += count_syscalls(ctx, sut, profile)
    except (OSError, subprocess.SubprocessError, ValueError, KeyError) as error:
        problems.append(f"{type(error).__name__}: {error}")
    finally:
        problems += rm.stop_system(sut)

    if perf_data.exists() and "throughput_rps" in profile:
        print("folding the samples ...", flush=True)
        try:
            folded = fold(
                args.perf,
                perf_data,
                collapse,
                run_dir / "perf.folded.gz",
                run_dir / "perf.log",
            )
            profile["cpu_ns"] = folded.cpu_ns
            profile["areas"] = ranked(folded.areas, folded.cpu_ns, 40)
            profile["self"] = ranked(folded.self_time, folded.cpu_ns, 25)
            profile["inclusive"] = ranked(folded.inclusive, folded.cpu_ns, 25)
            if folded.cpu_ns == 0:
                problems.append("perf recorded no samples")
        except (RuntimeError, OSError) as error:
            problems.append(f"{type(error).__name__}: {error}")
    profile["problems"] = problems
    profile["valid"] = not problems
    (run_dir / "profile.json").write_text(json.dumps(profile, indent=2) + "\n")
    manifest["finished"] = dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds")
    (run_dir / "run.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(report(profile))
    print(f"done: {run_dir}" + (f" ({len(problems)} problems)" if problems else ""))
    return 1 if problems else 0


# ---------------------------------------------------------------------------------------------
# The summary, as Markdown: printed at the end of a run, and bench/plot.py's block in
# docs/OPTIMISATIONS.md.


def thousands(value: float) -> str:
    return f"{value:,.0f}"


def cpu_ns(profile: dict[str, Any]) -> int:
    """The profile's CPU time in ns. Runs before the key's name changed stored the same sum, the
    folded counts', as "samples"."""
    return int(profile.get("cpu_ns", profile.get("samples", 0)))


def report(profile: dict[str, Any], rows: int = 12, perf_seconds: float | None = None) -> str:
    """The profile as Markdown. `perf_seconds`: perf's window, for runs whose profile.json
    doesn't hold it (their run.json does)."""
    out = [f"Profile `{profile['run']}`: {profile['point']}."]
    seconds = profile.get("perf_seconds", perf_seconds)
    total = cpu_ns(profile)
    if profile.get("throughput_rps") is not None:
        cpu = profile.get("server_cpu") or {}
        busiest = sorted(cpu.values(), reverse=True)[: int(profile.get("cores", 4))]
        shares = " / ".join(f"{v:.0%}" for v in busiest)
        line = f"While perf recorded: {thousands(profile['throughput_rps'])} requests/s; "
        if total and seconds:
            per_request = total / 1e3 / (profile["throughput_rps"] * seconds)
            line += (
                f"{total / 1e9:.1f} s of server CPU time in {seconds:g} s, "
                f"{total / 1e9 / seconds:.2f} CPUs, or {per_request:.2f} µs per request; "
            )
        out.append(line + f"the busiest server threads {shares} busy.")
    if profile.get("areas"):
        out += [
            "",
            "| Where the time went | CPU time (s) | Share |",
            "| --- | ---: | ---: |",
        ]
        out += [
            f"| {name} | {n / 1e9:.1f} | {pct:.1f}% |" for name, n, pct in profile["areas"][:rows]
        ]
        out += [
            "",
            "| coreshard function (with what it calls) | Share |",
            "| --- | ---: |",
        ]
        out += [f"| `{name}` | {pct:.1f}% |" for name, _, pct in profile["inclusive"][:rows]]
        out += ["", "| Leaf function (self time) | Share |", "| --- | ---: |"]
        out += [f"| `{name}` | {pct:.1f}% |" for name, _, pct in profile["self"][:rows]]
    trace = profile.get("strace")
    if trace:
        out += [
            "",
            f"Under strace: {thousands(trace['requests'])} requests at "
            f"{thousands(trace['throughput_rps'])} requests/s, "
            f"{trace['per_request']:.3f} system calls per request.",
            "",
            "| System call | Calls | Failed | Per request |",
            "| --- | ---: | ---: | ---: |",
        ]
        out += [
            f"| `{c['name']}` | {c['calls']:,} | {c['errors']:,} | {c['per_request']:.3f} |"
            for c in trace["calls"][:rows]
            if c["calls"] > 0
        ]
    if profile.get("problems"):
        out += ["", "Problems: " + "; ".join(profile["problems"])]
    return "\n".join(out)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--system", default="coreshard-sn", help="a coreshard system of the matrix")
    parser.add_argument("--seconds", type=float, default=30.0, help="perf's window (default 30)")
    parser.add_argument(
        "--strace-seconds",
        type=float,
        default=20.0,
        help="the memtier run under strace (20)",
    )
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "results/raw")
    parser.add_argument("--matrix", type=Path, default=REPO_ROOT / "bench/matrix.yaml")
    parser.add_argument("--workloads", type=Path, default=REPO_ROOT / "bench/workloads.yaml")
    parser.add_argument("--server", type=Path, default=REPO_ROOT / "build/release/coreshard-server")
    parser.add_argument(
        "--loadgen",
        type=Path,
        default=REPO_ROOT / "build/release/tools/loadgen/coreshard-loadgen",
    )
    parser.add_argument("--memtier", default="memtier_benchmark")
    parser.add_argument("--redis-server", default="redis-server")  # rm.environment() asks
    parser.add_argument("--perf", default="perf")
    parser.add_argument(
        "--report",
        type=Path,
        metavar="RUN",
        help="print the summary of a profile run and stop",
    )
    args = parser.parse_args()
    if args.report:
        manifest = json.loads((args.report / "run.json").read_text())
        profile = json.loads((args.report / "profile.json").read_text())
        print(report(profile, perf_seconds=manifest["settings"]["perf_seconds"]))
        return 0
    return run_profile(args)


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Runs a profile of the benchmark matrix (spec M6 task 5, §8 Method).

    python3 bench/run_matrix.py --profile all     # make bench-all: every figure, about 5 hours
    python3 bench/run_matrix.py --profile cv      # make bench-cv: the CV numbers, about 50 min
    python3 bench/run_matrix.py --profile quick   # make bench-quick: a 2-minute sanity check
    python3 bench/run_matrix.py --profile validate  # make bench-validate: memtier check, 15 min
    python3 bench/run_matrix.py --resume results/raw/<run-id>   # finish an interrupted run
    python3 bench/run_matrix.py --profile all --dry-run         # the plan and how long it takes

bench/matrix.yaml says what to run and bench/workloads.yaml what each workload is. For every
repetition of every point, this script starts the system under test pinned with taskset, preloads
the keys with coreshard-loadgen, runs a warm-up and then the measured run (memtier for throughput,
coreshard-loadgen for open-loop latency), stops the system and checks the run's validity:
zero errors, client threads under 90% CPU, coreshard-loadgen's send-lag p99 under 1 ms, a server
that is still up. A failed repetition runs again, up to --attempts times. The order of the
repetitions is shuffled with the matrix's seed, so slow drift (thermals, background work) is
spread over every system instead of landing on one.

Everything goes to results/raw/<run-id>/ (build/bench-runs/<run-id>/ for the quick, smoke and
validate checks): run.json (git SHA, profile, settings, tool versions, machine, the order), a copy
of results/ENVIRONMENT.md, and one directory per repetition with the exact command lines, every
tool's raw output and result.json, the summary bench/plot.py reads.
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import datetime as dt
import json
import os
import platform
import random
import shlex
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

import yaml

REPO_ROOT = Path(__file__).resolve().parents[1]
QUICK_BASELINE = REPO_ROOT / "bench/quick_baseline.json"
SCRATCH_PROFILES = {"quick", "smoke", "validate"}  # checks: build/bench-runs, never results/
HOST = "127.0.0.1"
CLOSED_TOOLS = {"memtier", "memtier-rate", "loadgen-closed"}
SAMPLE_INTERVAL_S = 0.5
CLK_TCK = os.sysconf("SC_CLK_TCK")


# ---------------------------------------------------------------------------------------------
# Settings: the matrix, resolved for one profile.


@dataclasses.dataclass(frozen=True)
class Point:
    """One configuration to measure, `repeats` times."""

    system: str
    cores: int
    tool: str  # memtier, memtier-rate, loadgen (open loop) or loadgen-closed
    workload: str
    distribution: str
    pipeline: int
    threads: int  # client threads
    connections: int  # client connections in total
    load: float | None = None  # open loop: this fraction of the peak point's median throughput
    rate: float | None = None  # open loop or memtier-rate: a fixed rate instead
    peak: str | None = None  # the id of the point whose throughput `load` multiplies

    @property
    def id(self) -> str:
        parts = [
            self.system,
            f"c{self.cores}",
            self.workload,
            self.distribution,
            self.tool,
            f"p{self.pipeline}",
            f"t{self.threads}x{self.connections}",
        ]
        if self.load is not None:
            parts.append(f"load{round(self.load * 100):03d}")
        if self.rate is not None:
            parts.append(f"rate{self.rate:g}")
        return ".".join(parts)


@dataclasses.dataclass
class Settings:
    profile: str
    seed: int
    timing: dict[str, float]
    limits: dict[str, float]
    data: dict[str, Any]
    systems: dict[str, dict[str, Any]]
    workloads: dict[str, dict[str, Any]]
    distributions: dict[str, dict[str, Any]]
    server_cpus: dict[int, list[int]]
    client_cpus: list[int]
    points: list[Point]
    groups: dict[str, list[str]]  # group -> ids of its points, in matrix order
    micro: dict[str, Any] | None


def parse_cpus(text: str | int) -> list[int]:
    cpus: list[int] = []
    for part in str(text).split(","):
        first, _, last = part.strip().partition("-")
        cpus.extend(range(int(first), int(last or first) + 1))
    return cpus


def auto_cpus(core_counts: list[int]) -> tuple[dict[int, list[int]], list[int]]:
    """CPUs for a small machine (CI): servers on the first half of the CPUs this process may use,
    clients on the rest. With too few CPUs, server threads share them: the numbers then mean
    nothing, but the pipeline still runs end to end, which is all a smoke run is for."""
    usable = sorted(os.sched_getaffinity(0))
    split = min(max(core_counts), max(1, len(usable) // 2))
    server = {n: [usable[i % split] for i in range(n)] for n in core_counts}
    return server, usable[split:] or usable


def load_settings(profile_name: str, matrix_path: Path, workloads_path: Path) -> Settings:
    matrix = yaml.safe_load(matrix_path.read_text())
    workloads = yaml.safe_load(workloads_path.read_text())
    profiles = matrix["profiles"]
    if profile_name not in profiles:
        sys.exit(f"STOP: no profile {profile_name!r} in {matrix_path}: {', '.join(profiles)}")
    profile = profiles[profile_name] or {}
    timing = {**matrix["timing"], **profile.get("timing", {})}
    limits = {**matrix["limits"], **profile.get("limits", {})}
    data = {**workloads["data"], **profile.get("data", {})}
    client_defaults = {**matrix["client"], **profile.get("client", {})}
    tool_swaps = profile.get("tools", {})
    only_systems = profile.get("systems")
    core_filter = profile.get("cores")

    points: dict[str, Point] = {}
    groups: dict[str, list[str]] = {}
    micro = None

    def add(group: str, point: Point) -> None:
        points.setdefault(point.id, point)
        groups.setdefault(group, [])
        if point.id not in groups[group]:
            groups[group].append(point.id)

    def cores_for(system: str, cores: list[int]) -> list[int]:
        """A profile's cores replace a group's: one list for every system, or one per system."""
        if isinstance(core_filter, dict):
            return list(core_filter.get(system, cores))
        if isinstance(core_filter, list):
            return list(core_filter)
        return cores

    for group in profile.get("groups", []):
        spec = matrix["groups"][group]
        if group == "micro":
            micro = spec
            continue
        client = {**client_defaults, **spec.get("client", {})}
        systems = [s for s in spec["systems"] if only_systems is None or s in only_systems]
        tools = spec.get("tools", [spec.get("tool")])
        for system in systems:
            for cores in cores_for(system, spec["cores"]):
                # N × Redis on one core is one Redis: the same point as Redis with io-threads 1.
                name = (
                    "redis"
                    if matrix["systems"][system]["kind"] == "redis-n" and cores == 1
                    else system
                )
                for workload in spec["workloads"]:
                    for distribution in spec["distributions"]:
                        common = {
                            "system": name,
                            "cores": cores,
                            "workload": workload,
                            "distribution": distribution,
                            "threads": client["threads"],
                            "connections": client["connections"],
                        }
                        if "loads" in spec:
                            peak_spec = spec["peak"]
                            # `system:` measures every system at the same offered load: that
                            # system's peak (M7's candidates, at coreshard-sn's).
                            peak = Point(
                                **{**common, "system": peak_spec.get("system", name)},
                                tool=tool_swaps.get(peak_spec["tool"], peak_spec["tool"]),
                                pipeline=peak_spec["pipeline"],
                            )
                            add(group, peak)
                            for load in profile.get("loads", spec["loads"]):
                                add(
                                    group,
                                    Point(
                                        **common,
                                        tool=tool_swaps.get(tools[0], tools[0]),
                                        pipeline=spec["pipeline"],
                                        load=float(load),
                                        peak=peak.id,
                                    ),
                                )
                            continue
                        for tool in tools:
                            add(
                                group,
                                Point(
                                    **common,
                                    tool=tool_swaps.get(tool, tool),
                                    pipeline=spec["pipeline"],
                                    rate=float(spec["rate"]) if "rate" in spec else None,
                                ),
                            )

    core_counts = sorted({p.cores for p in points.values()} | {1})
    if profile.get("cpus", matrix["cpus"]) == "auto":
        server_cpus, client_cpus = auto_cpus(core_counts)
    else:
        cpus = {**matrix["cpus"], **(profile.get("cpus") or {})}
        server_cpus = {int(n): parse_cpus(c) for n, c in cpus["server"].items()}
        client_cpus = parse_cpus(cpus["client"])
    return Settings(
        profile=profile_name,
        seed=int(matrix["seed"]),
        timing=timing,
        limits=limits,
        data=data,
        systems=matrix["systems"],
        workloads=workloads["workloads"],
        distributions=workloads["distributions"],
        server_cpus=server_cpus,
        client_cpus=client_cpus,
        points=list(points.values()),
        groups=groups,
        micro=micro,
    )


# ---------------------------------------------------------------------------------------------
# Processes: the system under test, CPU sampling, a few RESP commands.


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind((HOST, 0))
        return probe.getsockname()[1]


def taskset(cpus: list[int]) -> list[str]:
    return ["taskset", "-c", ",".join(map(str, cpus))]


def resp(port: int, *args: str, timeout: float = 10.0) -> bytes:
    """Sends one command and returns its reply's first line (enough for PING and DBSIZE)."""
    request = f"*{len(args)}\r\n" + "".join(f"${len(a)}\r\n{a}\r\n" for a in args)
    with socket.create_connection((HOST, port), timeout=timeout) as sock:
        sock.sendall(request.encode())
        reply = b""
        while not reply.endswith(b"\r\n"):
            chunk = sock.recv(4096)
            if not chunk:
                break
            reply += chunk
    return reply.strip()


def wait_until_ready(port: int, process: subprocess.Popen[bytes], seconds: float = 30.0) -> None:
    deadline = time.monotonic() + seconds
    while True:
        if process.poll() is not None:
            raise RuntimeError(f"the server exited with code {process.returncode} while starting")
        try:
            if resp(port, "PING", timeout=1.0) == b"+PONG":
                return
        except OSError:
            pass
        if time.monotonic() > deadline:
            raise RuntimeError(f"no reply to PING on port {port} after {seconds:.0f} s")
        time.sleep(0.05)


@dataclasses.dataclass
class Endpoint:
    index: int  # which server of the system (N x Redis has N)
    port: int
    first_key: int
    keys: int
    cpus: list[int]  # the CPUs its server runs on


@dataclasses.dataclass
class SystemUnderTest:
    endpoints: list[Endpoint]
    processes: list[subprocess.Popen[bytes]]
    commands: list[list[str]]
    logs: list[Any]


def split_keys(first: int, count: int, parts: int) -> list[tuple[int, int]]:
    """Contiguous ranges of key ids, one per Redis instance (spec §8: keys split on the client
    side). With uniform keys that is as fair as splitting by hash, and memtier can do it."""
    bounds = [first + count * i // parts for i in range(parts + 1)]
    return [(bounds[i], bounds[i + 1] - bounds[i]) for i in range(parts)]


def start_system(
    settings: Settings, args: argparse.Namespace, point: Point, rep_dir: Path
) -> SystemUnderTest:
    system = settings.systems[point.system]
    kind = system["kind"]
    cpus = settings.server_cpus[point.cores]
    first, keys = int(settings.data["first_key"]), int(settings.data["keys"])
    commands: list[list[str]] = []
    endpoints: list[Endpoint] = []
    if kind == "coreshard":
        port = free_port()
        cpu_list = ",".join(map(str, cpus))
        commands.append(
            [
                *taskset(cpus),
                *env_launcher(system),
                str(args.server),
                "--port",
                str(port),
                f"--mode={system['mode']}",
                "--threads",
                str(point.cores),
                "--cpus",
                cpu_list,
                *[str(a) for a in system.get("args", [])],
            ]
        )
        endpoints.append(Endpoint(0, port, first, keys, cpus))
    elif kind in ("redis", "redis-n"):
        instances = 1 if kind == "redis" else point.cores
        ranges = split_keys(first, keys, instances)
        for i in range(instances):
            port = free_port()
            data_dir = Path(tempfile.mkdtemp(prefix="coreshard-bench-redis-"))
            mine = cpus if kind == "redis" else [cpus[i]]
            io_threads = point.cores if kind == "redis" else 1
            commands.append(
                [
                    *taskset(mine),
                    str(args.redis_server),
                    str(REPO_ROOT / "bench/redis/redis.conf"),
                    "--port",
                    str(port),
                    "--dir",
                    str(data_dir),
                    "--io-threads",
                    str(io_threads),
                ]
            )
            endpoints.append(Endpoint(i, port, ranges[i][0], ranges[i][1], mine))
    else:
        raise ValueError(f"unknown system kind {kind!r}")
    processes, logs = [], []
    try:
        for i, command in enumerate(commands):
            log = (rep_dir / f"server-{i}.log").open("wb")
            logs.append(log)
            processes.append(subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT))
        for endpoint, process in zip(endpoints, processes, strict=True):
            wait_until_ready(endpoint.port, process)
            missing = [
                lib
                for lib in preload_libraries(system)
                if mapped_library(Path(f"/proc/{process.pid}/maps"), lib) is None
            ]
            if missing:
                raise RuntimeError(f"LD_PRELOAD={' '.join(missing)} isn't loaded in the server")
    except BaseException:
        stop_system(SystemUnderTest(endpoints, processes, commands, logs))
        raise
    return SystemUnderTest(endpoints, processes, commands, logs)


def env_launcher(system: dict[str, Any]) -> list[str]:
    """`env NAME=value ...` for a system's environment (M7's mimalloc: LD_PRELOAD), placed after
    taskset in the command line. Both exec what follows, so the PID stays the server's, which
    the CPU sampling and the profiler need; and commands.txt shows the variables."""
    env = system.get("env") or {}
    return ["env", *[f"{name}={value}" for name, value in env.items()]] if env else []


def preload_libraries(system: dict[str, Any]) -> list[str]:
    return str((system.get("env") or {}).get("LD_PRELOAD", "")).replace(":", " ").split()


def mapped_library(maps: Path, library: str) -> str | None:
    """The file a process has mapped for `library` (a name such as libmimalloc.so.2, or a path),
    or None. ld.so only warns about an LD_PRELOAD it can't load and runs the program anyway, so
    this is how a run knows that the allocator it measures is the one it asked for."""
    stem = Path(library).name.split(".so")[0]
    try:
        lines = maps.read_text().splitlines()
    except OSError:
        return None
    for line in lines:
        fields = line.split(maxsplit=5)
        if len(fields) == 6 and Path(fields[5]).name.startswith(stem + ".so"):
            return fields[5]
    return None


def preload_check(library: str) -> dict[str, str] | None:
    """Loads `library` with LD_PRELOAD into a short-lived process: the file it maps and the
    Debian package and version that file comes from, or None if it doesn't load."""
    done = subprocess.run(
        ["env", f"LD_PRELOAD={library}", "cat", "/proc/self/maps"],
        capture_output=True,
        text=True,
        check=False,
    )
    with tempfile.NamedTemporaryFile("w", suffix=".maps") as maps:
        maps.write(done.stdout)
        maps.flush()
        path = mapped_library(Path(maps.name), library)
    if path is None:
        return None
    found = {"path": path}
    with contextlib.suppress(OSError):
        owner = subprocess.run(["dpkg", "-S", path], capture_output=True, text=True, check=False)
        if owner.returncode == 0 and ": " in owner.stdout:
            package = owner.stdout.split(": ", 1)[0].split(":")[0]  # libmimalloc2.0:amd64: path
            found["package"] = package
            found["version"] = capture(["dpkg-query", "-W", "-f=${Version}", package])
    return found


def ldconfig_paths(library: str) -> list[str]:
    """Paths the dynamic linker's cache knows for `library`'s name with any version suffix:
    libmimalloc.so.2.0 as well as libmimalloc.so.2, so no exact soname has to be guessed."""
    stem = Path(library).name.split(".so")[0]
    ldconfig = shutil.which("ldconfig") or "/sbin/ldconfig"
    paths = []
    for line in capture([ldconfig, "-p"]).splitlines():
        name, arrow, path = line.strip().partition(" => ")
        if arrow and name.split(" ")[0].startswith(stem + ".so") and path not in paths:
            paths.append(path)
    return paths


def prepare_preloads(settings: Settings, names: set[str]) -> dict[str, dict[str, str]]:
    """Before a run: every LD_PRELOAD of the systems in `names`, as a name or path that loads
    here, written back into their settings so that each server's command line uses it. Returns,
    for run.json, the file each one loads and its package's version. Stops if one won't load."""
    found: dict[str, dict[str, str]] = {}
    for name in sorted(names):
        system = settings.systems[name]
        libraries = preload_libraries(system)
        if not libraries:
            continue
        resolved = []
        for library in libraries:
            for candidate in [library, *ldconfig_paths(library)]:
                info = preload_check(candidate)
                if info is not None:
                    found[library] = info | {"as": candidate}
                    resolved.append(candidate)
                    break
            else:
                hint = " (sudo apt install libmimalloc2.0)" if "mimalloc" in library else ""
                sys.exit(f"STOP: LD_PRELOAD={library} doesn't load here{hint}")
        settings.systems[name] = {
            **system,
            "env": {**system["env"], "LD_PRELOAD": " ".join(resolved)},
        }
    return found


def stop_system(sut: SystemUnderTest) -> list[str]:
    """SIGTERM, then the exit codes: a server that died or failed to stop invalidates the run."""
    problems = []
    for process in sut.processes:
        if process.poll() is not None:
            problems.append(f"a server exited by itself with code {process.returncode}")
            continue
        process.send_signal(signal.SIGTERM)
    for process in sut.processes:
        try:
            code = process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            problems.append("a server didn't stop within 30 s of SIGTERM")
            continue
        if code not in (0, -signal.SIGTERM):
            problems.append(f"a server exited with code {code} after SIGTERM")
    for log in sut.logs:
        log.close()
    return problems


def thread_ticks(pid: int) -> dict[int, tuple[str, int]]:
    """Every thread of a process: tid -> (name, user + system CPU time in clock ticks)."""
    ticks = {}
    with contextlib.suppress(OSError):
        for task in Path(f"/proc/{pid}/task").iterdir():
            with contextlib.suppress(OSError, ValueError, IndexError):
                stat = (task / "stat").read_text()
                name = stat[stat.index("(") + 1 : stat.rindex(")")]
                fields = stat[stat.rindex(")") + 2 :].split()
                ticks[int(task.name)] = (name, int(fields[11]) + int(fields[12]))
    return ticks


def busy_fractions(
    before: dict[int, tuple[str, int]], after: dict[int, tuple[str, int]], seconds: float
) -> dict[str, float]:
    """Each thread's share of one CPU between two samples, keyed "name/tid"."""
    out = {}
    for tid, (name, ticks) in after.items():
        start = before.get(tid, (name, 0))[1]
        out[f"{name}/{tid}"] = round((ticks - start) / CLK_TCK / max(seconds, 1e-9), 4)
    return out


def run_sampled(
    commands: list[list[str]], logs: list[Path], timeout: float
) -> tuple[list[int], dict[str, float]]:
    """Runs client processes side by side, sampling their threads' CPU time until they exit.
    Returns their exit codes and each thread's busy fraction over the run."""
    processes = []
    for command, log in zip(commands, logs, strict=True):
        with log.open("wb") as out:
            processes.append(subprocess.Popen(command, stdout=out, stderr=subprocess.STDOUT))
    started = time.monotonic()
    first = {p.pid: thread_ticks(p.pid) for p in processes}
    last = dict(first)
    last_at = started
    deadline = started + timeout
    while any(p.poll() is None for p in processes):
        if time.monotonic() > deadline:
            for p in processes:
                p.kill()
            break
        time.sleep(SAMPLE_INTERVAL_S)
        for p in processes:
            sample = thread_ticks(p.pid)
            if sample:
                last[p.pid] = sample
        last_at = time.monotonic()
    codes = [p.wait() for p in processes]
    busy: dict[str, float] = {}
    for p in processes:
        busy.update(busy_fractions(first[p.pid], last[p.pid], last_at - started))
    return codes, busy


# ---------------------------------------------------------------------------------------------
# The two load generators.


def memtier_command(
    settings: Settings,
    args: argparse.Namespace,
    point: Point,
    endpoint: Endpoint,
    parts: int,
    seconds: float,
    json_path: Path,
) -> list[str]:
    """memtier against one server. N x Redis runs N of these side by side, each on its share of
    the client CPUs and threads, each over its instance's range of keys."""
    workload = settings.workloads[point.workload]
    theta = float(settings.distributions[point.distribution]["theta"])
    threads = max(1, point.threads // parts)
    per_thread = max(1, point.connections // point.threads)
    # One client CPU per thread, as coreshard-loadgen gets: the validate group's two tools then
    # run on the same CPU. (Every other memtier point has a thread per client CPU.)
    cpus = settings.client_cpus[: max(1, point.threads)]
    command = [
        *taskset(split_list(cpus, parts)[endpoint.index]),
        str(args.memtier),
        f"--server={HOST}",
        f"--port={endpoint.port}",
        "--protocol=redis",
        f"--threads={threads}",
        f"--clients={per_thread}",
        f"--pipeline={point.pipeline}",
        f"--test-time={max(1, round(seconds))}",
        f"--data-size={settings.data['value_size']}",
        f"--key-prefix={settings.data['key_prefix']}",
        f"--key-minimum={endpoint.first_key}",
        f"--key-maximum={endpoint.first_key + endpoint.keys - 1}",
        "--distinct-client-seed",  # otherwise every connection asks for the same keys in step
        "--hide-histogram",
        "--print-percentiles=50,90,99,99.9",
        f"--json-out-file={json_path}",
    ]
    pattern = "Z" if theta > 0 else "R"
    if workload.get("mget"):
        # Each __key__ is drawn on its own: an MGET of 10 independent keys.
        keys = " ".join(["__key__"] * int(workload.get("mget_keys", 10)))
        command += [f"--command=mget {keys}", f"--command-key-pattern={pattern}"]
    else:
        sets, gets = int(workload.get("set", 0)), int(workload.get("get", 0))
        divisor = max(1, gcd(sets, gets))
        command += [
            f"--ratio={sets // divisor}:{gets // divisor}",
            f"--key-pattern={pattern}:{pattern}",
        ]
    if theta > 0:
        command.append(f"--key-zipf-exp={theta:g}")
    if point.tool == "memtier-rate":
        per_connection = (point.rate or 0.0) / (threads * per_thread * parts)
        command.append(f"--rate-limiting={max(1, round(per_connection))}")
    return command


def gcd(a: int, b: int) -> int:
    while b:
        a, b = b, a % b
    return a


def split_list(items: list[int], parts: int) -> list[list[int]]:
    """`items` in `parts` contiguous groups of nearly equal size (each at least one item)."""
    if len(items) < parts:
        return [[items[i % len(items)]] for i in range(parts)]
    return [items[len(items) * i // parts : len(items) * (i + 1) // parts] for i in range(parts)]


def find_key(tree: Any, wanted: str) -> Any:
    """The first value under key `wanted` anywhere in a JSON tree (memtier's layout varies)."""
    if isinstance(tree, dict):
        if wanted in tree:
            return tree[wanted]
        for value in tree.values():
            found = find_key(value, wanted)
            if found is not None:
                return found
    return None


def parse_memtier(path: Path) -> dict[str, Any]:
    """Totals from memtier's --json-out-file: ops/s, latency percentiles (ms in the file, us here)
    and errors. Percentile keys are p50.00 in older memtier and p50.000 in newer: read either."""
    tree = json.loads(path.read_text())
    stats = tree.get("ALL STATS") or find_key(tree, "ALL STATS") or {}
    totals = stats.get("Totals") or {}
    percentiles = {}
    for key, value in (totals.get("Percentile Latencies") or {}).items():
        with contextlib.suppress(ValueError, TypeError):
            percentiles[float(key.lstrip("p"))] = float(value) * 1000.0
    errors = 0
    for name in ("Errors", "Connection Errors"):
        with contextlib.suppress(ValueError, TypeError):
            errors += int(float(totals.get(name, 0) or 0))
    return {
        "ops_per_sec": float(totals.get("Ops/sec", 0.0)),
        "count": float(totals.get("Count", 0.0)),
        "latency_us": {f"p{k:g}": v for k, v in sorted(percentiles.items())},
        "errors": errors,
        "cpu": stats.get("CPU"),  # newer memtier: its own CPU accounting
    }


def loadgen_command(
    settings: Settings,
    args: argparse.Namespace,
    point: Point,
    endpoint: Endpoint,
    rate: float | None,
    rep: int,
    files: tuple[Path, Path],
) -> list[str]:
    workload = settings.workloads[point.workload]
    theta = float(settings.distributions[point.distribution]["theta"])
    mix = ",".join(f"{op}:{workload[op]}" for op in ("get", "set", "mget") if workload.get(op))
    command = [
        *taskset(settings.client_cpus[: max(1, point.threads)]),
        str(args.loadgen),
        "--host",
        HOST,
        "--port",
        str(endpoint.port),
        "--threads",
        str(point.threads),
        "--connections",
        str(max(1, point.connections // point.threads)),
        "--pipeline",
        str(point.pipeline),
        "--warmup",
        f"{settings.timing['warmup_s']:g}",
        "--duration",
        f"{settings.timing['measure_s']:g}",
        "--drain",
        f"{settings.timing['drain_s']:g}",
        "--mix",
        mix,
        "--mget-keys",
        str(workload.get("mget_keys", 10)),
        "--keys",
        str(endpoint.keys),
        "--first-key",
        str(endpoint.first_key),
        "--key-prefix",
        settings.data["key_prefix"],
        "--value-size",
        str(settings.data["value_size"]),
        "--seed",
        str(settings.seed + rep),
        "--max-thread-cpu",
        f"{settings.limits['client_cpu']:g}",
        "--max-lag-p99-us",
        f"{settings.limits['send_lag_p99_us']:g}",
        "--json",
        str(files[0]),
        "--hgrm",
        str(files[1]),
    ]
    if theta > 0:
        command += ["--distribution", "zipf", "--zipf-theta", f"{theta:g}"]
    if point.tool == "loadgen-closed":
        command.append("--closed-loop")
    else:
        command += ["--rate", f"{rate:.3f}"]
    return command


def preload(
    settings: Settings, args: argparse.Namespace, sut: SystemUnderTest, rep_dir: Path
) -> list[str]:
    problems = []
    commands = []
    for endpoint in sut.endpoints:
        commands.append(
            [
                *taskset(settings.client_cpus),
                str(args.loadgen),
                "--preload",
                "--host",
                HOST,
                "--port",
                str(endpoint.port),
                "--threads",
                str(min(4, len(settings.client_cpus))),
                "--connections",
                "4",
                "--keys",
                str(endpoint.keys),
                "--first-key",
                str(endpoint.first_key),
                "--key-prefix",
                settings.data["key_prefix"],
                "--value-size",
                str(settings.data["value_size"]),
            ]
        )
    logs = [rep_dir / f"preload-{i}.log" for i in range(len(commands))]
    codes, _ = run_sampled(commands, logs, timeout=600)
    write_commands(rep_dir, "preload", commands)
    for i, code in enumerate(codes):
        if code != 0:
            problems.append(f"preload {i} exited with code {code}: {logs[i].read_text().strip()}")
    for endpoint in sut.endpoints:
        held = resp(endpoint.port, "DBSIZE")
        if held != f":{endpoint.keys}".encode():
            problems.append(f"DBSIZE is {held.decode()!r} after preloading {endpoint.keys} keys")
    return problems


def write_commands(rep_dir: Path, stage: str, commands: list[list[str]]) -> None:
    with (rep_dir / "commands.txt").open("a") as out:
        for command in commands:
            out.write(f"{stage}: {shlex.join(command)}\n")


# ---------------------------------------------------------------------------------------------
# One repetition.


def measure_rep(
    settings: Settings,
    args: argparse.Namespace,
    point: Point,
    rep: int,
    rep_dir: Path,
    peaks: dict[str, float],
) -> dict[str, Any]:
    rep_dir.mkdir(parents=True, exist_ok=True)
    (rep_dir / "commands.txt").write_text("")
    reasons: list[str] = []
    result: dict[str, Any] = {
        "point": dataclasses.asdict(point),
        "point_id": point.id,
        "rep": rep,
        "started": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
    }
    rate = point.rate
    if point.load is not None:
        peak = peaks.get(point.peak or "")
        if not peak:
            return {**result, "valid": False, "reasons": ["its peak point has no valid result"]}
        rate = point.load * peak
    result["offered_rps"] = rate if point.tool == "loadgen" else None
    sut = start_system(settings, args, point, rep_dir)
    write_commands(rep_dir, "server", sut.commands)
    try:
        reasons += preload(settings, args, sut, rep_dir)
        if not reasons:
            reasons += run_tool(settings, args, point, rep, rep_dir, sut, rate, result)
    finally:
        reasons += stop_system(sut)
    result["valid"] = not reasons
    result["reasons"] = reasons
    return result


def run_tool(
    settings: Settings,
    args: argparse.Namespace,
    point: Point,
    rep: int,
    rep_dir: Path,
    sut: SystemUnderTest,
    rate: float | None,
    result: dict[str, Any],
) -> list[str]:
    reasons = []
    warmup, measure = settings.timing["warmup_s"], settings.timing["measure_s"]
    server_pids = [p.pid for p in sut.processes]
    if point.tool in ("memtier", "memtier-rate"):
        parts = len(sut.endpoints)
        # The warm-up is a run of its own, whose output is kept but not used.
        warm = [
            memtier_command(settings, args, point, e, parts, warmup, rep_dir / f"warmup-{i}.json")
            for i, e in enumerate(sut.endpoints)
        ]
        write_commands(rep_dir, "warm-up", warm)
        codes, _ = run_sampled(
            warm, [rep_dir / f"warmup-{i}.log" for i in range(parts)], warmup + 120
        )
        if any(codes):
            return [f"the memtier warm-up exited with codes {codes}"]
        runs = [
            memtier_command(settings, args, point, e, parts, measure, rep_dir / f"memtier-{i}.json")
            for i, e in enumerate(sut.endpoints)
        ]
        write_commands(rep_dir, "measure", runs)
        before = {pid: thread_ticks(pid) for pid in server_pids}
        started = time.monotonic()
        codes, busy = run_sampled(
            runs, [rep_dir / f"memtier-{i}.log" for i in range(parts)], measure + 120
        )
        elapsed = time.monotonic() - started
        result["server_cpu"] = server_busy(server_pids, before, elapsed)
        if any(codes):
            reasons.append(f"memtier exited with codes {codes}")
        totals = [parse_memtier(rep_dir / f"memtier-{i}.json") for i in range(parts)]
        result["throughput_rps"] = sum(t["ops_per_sec"] for t in totals)
        # Closed-loop latency, kept for the low-load cross-check only (never reported as latency).
        result["closed_loop_latency_us"] = totals[0]["latency_us"] if parts == 1 else None
        errors = sum(t["errors"] for t in totals)
        if errors:
            reasons.append(f"memtier counted {errors} errors")
        worker = {k: v for k, v in busy.items() if v > 0.02}
        result["client_cpu"] = worker
        hot = max(worker.values(), default=0.0)
        result["client_cpu_max"] = hot
        if hot > settings.limits["client_cpu"]:
            reasons.append(f"a memtier thread used {hot:.0%} CPU: the client may be the bottleneck")
        if result["throughput_rps"] <= 0:
            reasons.append("memtier reported no throughput")
        return reasons

    # coreshard-loadgen: warm-up and measured window in one run.
    endpoint = sut.endpoints[0]
    files = (rep_dir / "loadgen.json", rep_dir / "loadgen.hgrm")
    command = loadgen_command(settings, args, point, endpoint, rate, rep, files)
    write_commands(rep_dir, "measure", [command])
    before = {pid: thread_ticks(pid) for pid in server_pids}
    started = time.monotonic()
    timeout = warmup + measure + settings.timing["drain_s"] + 120
    codes, _ = run_sampled([command], [rep_dir / "loadgen.log"], timeout)
    result["server_cpu"] = server_busy(server_pids, before, time.monotonic() - started)
    if not files[0].exists():
        return [f"coreshard-loadgen exited with code {codes[0]} and no summary"]
    summary = json.loads(files[0].read_text())
    result["throughput_rps"] = summary["throughput_rps"]
    result["client_cpu_max"] = summary["max_thread_cpu"]
    if point.tool == "loadgen":
        result["latency_us"] = summary["latency_us"]
        result["send_lag_us"] = summary["send_lag_us"]
        # Timed from the send, as memtier times: for the validate group's comparison only.
        result["latency_from_send_us"] = summary.get("latency_from_send_us")
    else:
        result["closed_loop_latency_us"] = summary["latency_us"]
    reasons += summary["invalid_reasons"]
    if codes[0] not in (0, 3):
        reasons.append(f"coreshard-loadgen exited with code {codes[0]}")
    return reasons


def server_busy(pids: list[int], before: dict[int, Any], seconds: float) -> dict[str, float]:
    busy: dict[str, float] = {}
    for pid in pids:
        busy.update(busy_fractions(before.get(pid, {}), thread_ticks(pid), seconds))
    return {k: v for k, v in sorted(busy.items(), key=lambda kv: -kv[1]) if v > 0.01}


# ---------------------------------------------------------------------------------------------
# The micro group: F4 and F5.


def run_micro(settings: Settings, args: argparse.Namespace, run_dir: Path) -> None:
    spec = settings.micro or {}
    out = run_dir / "micro"
    out.mkdir(exist_ok=True)
    if "dict_bench" in spec and not (out / "dict_bench.json").exists():
        cpu = settings.server_cpus[min(settings.server_cpus)][0]  # a server CPU: 2 on the reference
        command = [
            *taskset([cpu]),
            str(args.dict_bench),
            f"--benchmark_filter={spec['dict_bench'].get('filter', 'Growth')}",
            f"--benchmark_out={out / 'dict_bench.json'}",
            "--benchmark_out_format=json",
        ]
        print(f"micro: {shlex.join(command)}", flush=True)
        with (out / "dict_bench.log").open("wb") as log:
            code = subprocess.run(
                command, stdout=log, stderr=subprocess.STDOUT, check=False
            ).returncode
        if code != 0:
            sys.exit(f"STOP: dict_bench exited with code {code}; see {out / 'dict_bench.log'}")
    if "memory_per_key" in spec and not (out / "memory_per_key.json").exists():
        command = [
            sys.executable,
            str(REPO_ROOT / "bench/memory_per_key.py"),
            "--keys",
            str(spec["memory_per_key"].get("keys", 10_000_000)),
            "--value-size",
            str(settings.data["value_size"]),
            "--server",
            str(args.server),
            "--redis",
            str(args.redis_server),
            "--json",
            str(out / "memory_per_key.json"),
        ]
        print(f"micro: {shlex.join(command)}", flush=True)
        with (out / "memory_per_key.log").open("wb") as log:
            code = subprocess.run(
                command, stdout=log, stderr=subprocess.STDOUT, check=False
            ).returncode
        if code != 0:
            sys.exit(f"STOP: memory_per_key.py exited with code {code}; see its log in {out}")


# ---------------------------------------------------------------------------------------------
# The run: manifest, order, resume.


def capture(command: list[str]) -> str:
    try:
        done = subprocess.run(command, capture_output=True, text=True, timeout=30, check=False)
    except OSError as error:
        return f"unavailable: {error}"
    return (done.stdout + done.stderr).strip()


def environment(args: argparse.Namespace) -> dict[str, Any]:
    def first_line(text: str) -> str:
        return text.splitlines()[0] if text else ""

    versions = {
        "coreshard-server": first_line(capture([str(args.server), "--version"])),
        "coreshard-loadgen": first_line(capture([str(args.loadgen), "--version"])),
        "redis-server": first_line(capture([str(args.redis_server), "--version"])),
        "memtier_benchmark": first_line(capture([str(args.memtier), "--version"])),
        "python": platform.python_version(),
        "pyyaml": yaml.__version__,
    }
    return {
        "versions": versions,
        "uname": " ".join(platform.uname()),
        "nproc": os.cpu_count(),
        "usable_cpus": sorted(os.sched_getaffinity(0)),
        "lscpu": capture(["lscpu"]),
        "git_sha": capture(["git", "-C", str(REPO_ROOT), "rev-parse", "HEAD"]),
        "git_dirty": bool(
            capture(["git", "-C", str(REPO_ROOT), "status", "--porcelain", "--untracked-files=no"])
        ),
    }


def plan(settings: Settings) -> list[tuple[int, list[tuple[Point, int]]]]:
    """The repetitions in two phases, each shuffled: open-loop points need their peak first."""
    repeats = int(settings.timing["repeats"])
    phases = []
    for phase, points in enumerate(
        ([p for p in settings.points if p.peak is None], [p for p in settings.points if p.peak])
    ):
        order = [(p, rep) for p in points for rep in range(1, repeats + 1)]
        random.Random(settings.seed + phase).shuffle(order)
        phases.append((phase, order))
    return phases


def estimate_s(settings: Settings) -> float:
    per_rep = settings.timing["warmup_s"] + settings.timing["measure_s"] + 8  # start, preload, stop
    total = per_rep * len(settings.points) * int(settings.timing["repeats"])
    if settings.micro:
        total += 600
    return total


def median_throughput(results: list[dict[str, Any]]) -> float | None:
    good = [r["throughput_rps"] for r in results if r.get("valid") and r.get("throughput_rps")]
    return statistics.median(good) if good else None


def rep_dir_of(run_dir: Path, point: Point, rep: int) -> Path:
    return run_dir / "points" / point.id / f"rep{rep}"


def final_result(rep_dir: Path) -> dict[str, Any] | None:
    path = rep_dir / "result.json"
    return json.loads(path.read_text()) if path.exists() else None


def run(settings: Settings, args: argparse.Namespace, run_dir: Path) -> int:
    phases = plan(settings)
    total = sum(len(order) for _, order in phases)
    done = 0
    failed = 0
    peaks: dict[str, float] = {}
    for phase, order in phases:
        if phase == 1:  # every peak point has run: their medians set the open-loop rates
            for point in settings.points:
                results = [
                    final_result(rep_dir_of(run_dir, point, r))
                    for r in range(1, int(settings.timing["repeats"]) + 1)
                ]
                median = median_throughput([r for r in results if r])
                if median:
                    peaks[point.id] = median
        for point, rep in order:
            done += 1
            rep_dir = rep_dir_of(run_dir, point, rep)
            if final_result(rep_dir) is not None:
                continue  # resumed: this repetition already has its final result
            result: dict[str, Any] = {}
            for attempt in range(1, args.attempts + 1):
                attempt_dir = (
                    rep_dir
                    if attempt == 1
                    else rep_dir.with_name(f"{rep_dir.name}-attempt{attempt}")
                )
                try:
                    result = measure_rep(settings, args, point, rep, attempt_dir, peaks)
                except (
                    RuntimeError,
                    OSError,
                    subprocess.SubprocessError,
                    ValueError,
                    KeyError,
                ) as error:
                    result = {
                        "point": dataclasses.asdict(point),
                        "point_id": point.id,
                        "rep": rep,
                        "valid": False,
                        "reasons": [f"{type(error).__name__}: {error}"],
                    }
                result["attempt"] = attempt
                result["dir"] = attempt_dir.relative_to(run_dir).as_posix()
                (attempt_dir / "attempt.json").parent.mkdir(parents=True, exist_ok=True)
                (attempt_dir / "attempt.json").write_text(json.dumps(result, indent=2) + "\n")
                if result.get("valid"):
                    break
                print(f"    attempt {attempt} invalid: {'; '.join(result['reasons'])}", flush=True)
            rep_dir.mkdir(parents=True, exist_ok=True)
            (rep_dir / "result.json").write_text(json.dumps(result, indent=2) + "\n")
            failed += 0 if result.get("valid") else 1
            shown = (
                f"{result.get('throughput_rps', 0):,.0f} req/s"
                if result.get("throughput_rps")
                else "-"
            )
            status = "valid" if result.get("valid") else "INVALID"
            print(f"[{done}/{total}] {point.id} rep {rep}: {shown} ({status})", flush=True)
    if settings.micro:
        run_micro(settings, args, run_dir)
    return failed


def quick_report(settings: Settings, run_dir: Path, save: bool) -> int:
    """make bench-quick's result lines, against bench/quick_baseline.json (spec §7: no silent
    slowdown over 10% before merging a performance change). Exit status 2 flags one."""
    repeats = int(settings.timing["repeats"])
    rows: dict[str, dict[str, float] | None] = {}
    for point in settings.points:
        results = [final_result(rep_dir_of(run_dir, point, r)) for r in range(1, repeats + 1)]
        valid = [r for r in results if r and r.get("valid")]
        if not valid:
            rows[point.id] = None
            continue
        row = {"throughput_rps": statistics.median(r["throughput_rps"] for r in valid)}
        if point.tool == "loadgen":
            row["p99_us"] = statistics.median(r["latency_us"]["p99"] for r in valid)
        rows[point.id] = row
    baseline = json.loads(QUICK_BASELINE.read_text()) if QUICK_BASELINE.exists() else None
    status = 0
    for point_id, row in rows.items():
        line = f"bench-quick: {point_id}: "
        if row is None:
            print(line + "no valid result")
            status = max(status, 1)
            continue
        line += f"{row['throughput_rps']:,.0f} req/s"
        if "p99_us" in row:
            line += f", p99 {row['p99_us']:,.1f} us"
        old = ((baseline or {}).get("points") or {}).get(point_id)
        # Closed-loop throughput only: an open-loop point's throughput is the rate it was given.
        if old and "p99_us" not in row:
            change = row["throughput_rps"] / old["throughput_rps"] - 1.0
            line += f" (baseline {old['throughput_rps']:,.0f}: {change:+.1%})"
            if change < -0.10:
                line += ": SLOWER BY MORE THAN 10%"
                status = max(status, 2)
        print(line)
    if save:
        QUICK_BASELINE.write_text(
            json.dumps({"run": run_dir.name, "points": rows}, indent=2, sort_keys=True) + "\n"
        )
        print(
            f"saved {QUICK_BASELINE.relative_to(REPO_ROOT)}: commit it with the change it measures"
        )
    elif baseline is None:
        print("no bench/quick_baseline.json yet: make bench-quick-baseline saves this run as one")
    return status


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--profile", help="a profile of bench/matrix.yaml: all, cv, validate, quick, smoke"
    )
    parser.add_argument("--resume", type=Path, help="finish this run directory")
    parser.add_argument(
        "--out",
        type=Path,
        help="where runs go (default: results/raw; build/bench-runs for the checks: quick, smoke"
        " and validate)",
    )
    parser.add_argument(
        "--save-baseline", action="store_true", help="quick: save this run as the baseline"
    )
    parser.add_argument("--matrix", type=Path, default=REPO_ROOT / "bench/matrix.yaml")
    parser.add_argument("--workloads", type=Path, default=REPO_ROOT / "bench/workloads.yaml")
    parser.add_argument("--server", type=Path, default=REPO_ROOT / "build/release/coreshard-server")
    parser.add_argument(
        "--loadgen", type=Path, default=REPO_ROOT / "build/release/tools/loadgen/coreshard-loadgen"
    )
    parser.add_argument(
        "--dict-bench", type=Path, default=REPO_ROOT / "build/release/bench/micro/dict_bench"
    )
    parser.add_argument("--memtier", default="memtier_benchmark")
    parser.add_argument("--redis-server", default="redis-server")
    parser.add_argument("--attempts", type=int, default=3, help="tries per repetition (default 3)")
    parser.add_argument("--dry-run", action="store_true", help="print the plan and stop")
    args = parser.parse_args()

    if args.resume:
        run_dir = args.resume.resolve()
        manifest = json.loads((run_dir / "run.json").read_text())
        profile = manifest["profile"]
    elif args.profile:
        profile = args.profile
        run_dir = None
    else:
        parser.error("give --profile or --resume")
    settings = load_settings(profile, args.matrix, args.workloads)
    seconds = estimate_s(settings)
    minutes = max(1, round(seconds / 60))
    duration = f"{seconds / 3600:.1f} h" if seconds >= 3600 else f"{minutes} min"
    print(
        f"profile {profile}: {len(settings.points)} points x {int(settings.timing['repeats'])} "
        f"repetitions, about {duration}",
        flush=True,
    )
    if args.dry_run:
        for phase, order in plan(settings):
            print(f"phase {phase + 1}: {len(order)} repetitions")
        for group, ids in settings.groups.items():
            print(f"  {group}: {len(ids)} points")
            for point_id in ids:
                print(f"    {point_id}")
        return 0

    for tool in ("server", "loadgen"):
        if not Path(getattr(args, tool)).is_file():
            sys.exit(f"STOP: no {getattr(args, tool)}: build it first (make build)")
    kinds = {settings.systems[p.system]["kind"] for p in settings.points}
    needs = {
        "taskset": True,
        args.memtier: any(p.tool.startswith("memtier") for p in settings.points),
        args.redis_server: bool(kinds & {"redis", "redis-n"}) or bool(settings.micro),
    }
    for program, needed in needs.items():
        if needed and shutil.which(program) is None and not Path(program).is_file():
            sys.exit(f"STOP: {program} isn't installed (or pass its path)")
    preloads = prepare_preloads(settings, {p.system for p in settings.points})
    wanted = set(sum(settings.server_cpus.values(), [])) | set(settings.client_cpus)
    usable = os.sched_getaffinity(0)
    if not wanted <= usable:
        sys.exit(
            f"STOP: bench/matrix.yaml uses CPUs {sorted(wanted - usable)}, "
            f"but this process may only use {sorted(usable)}"
        )

    if run_dir is None:
        sha = capture(["git", "-C", str(REPO_ROOT), "rev-parse", "--short=7", "HEAD"])
        stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
        out = args.out or REPO_ROOT / (
            "build/bench-runs" if profile in SCRATCH_PROFILES else "results/raw"
        )
        run_dir = (out / f"{stamp}-{profile}-{sha}").resolve()
        run_dir.mkdir(parents=True)
        manifest = {
            "profile": profile,
            "command": shlex.join([sys.executable, *sys.argv]),
            "started": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
            "settings": {
                "seed": settings.seed,
                "timing": settings.timing,
                "limits": settings.limits,
                "data": settings.data,
                "server_cpus": settings.server_cpus,
                "client_cpus": settings.client_cpus,
                "groups": settings.groups,
                "systems": settings.systems,
                "workloads": settings.workloads,
                "distributions": settings.distributions,
            },
            "points": [dataclasses.asdict(p) | {"id": p.id} for p in settings.points],
            "order": [[p.id, rep] for _, order in plan(settings) for p, rep in order],
            "environment": environment(args) | ({"preloads": preloads} if preloads else {}),
        }
        (run_dir / "run.json").write_text(json.dumps(manifest, indent=2) + "\n")
        for name in ("matrix.yaml", "workloads.yaml", "redis/redis.conf"):
            target = run_dir / "config" / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(REPO_ROOT / "bench" / name, target)
        if (REPO_ROOT / "results/ENVIRONMENT.md").exists():
            shutil.copy(REPO_ROOT / "results/ENVIRONMENT.md", run_dir / "ENVIRONMENT.md")
    print(f"run directory: {run_dir}", flush=True)
    failed = run(settings, args, run_dir)
    manifest = json.loads((run_dir / "run.json").read_text())
    manifest["finished"] = dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds")
    manifest["invalid_repetitions"] = failed
    (run_dir / "run.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"done: {run_dir} ({failed} repetitions still invalid after {args.attempts} attempts)")
    if profile == "quick":
        return quick_report(settings, run_dir, args.save_baseline)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

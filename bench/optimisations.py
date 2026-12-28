#!/usr/bin/env python3
"""M7's optimisation table: each candidate against coreshard sn, from one `make bench-opt` run.

    python3 bench/optimisations.py                     # the newest results/raw/*-opt-* run
    python3 bench/optimisations.py results/raw/<run-id>
    python3 bench/optimisations.py --no-docs           # print it; leave docs/OPTIMISATIONS.md

`make bench-opt` (at the tag m7-candidates, where the candidates and bench/matrix.yaml's
profile `opt` still exist) measured coreshard sn and each candidate in one shuffled session, 5
runs of each: closed-loop throughput with memtier at pipeline depth 16 (group opt-throughput,
F1's headline configuration), and coreshard-loadgen's p99 at 70% of coreshard sn's peak at
depth 1 (group opt-latency), the same offered load for every candidate. This script reads only
the run's raw data, so it works on any commit, and writes the table into
docs/OPTIMISATIONS.md's generated block "optimisations".

The rule for keeping a change (spec M7: "keep a change only if it beats the run-to-run spread by
more than 5%"): one of the two numbers improves by more than 5%, and every one of the change's
runs beats every one of coreshard sn's, so the gain is larger than the spread; and neither number
gets worse by the same test.
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
OPTIMISATIONS = REPO_ROOT / "docs/OPTIMISATIONS.md"
BASELINE = "coreshard-sn"
THRESHOLD = 0.05  # spec M7: more than 5%


@dataclass
class Metric:
    """One number of one system: its value in each valid run."""

    values: list[float]

    @property
    def median(self) -> float:
        return statistics.median(self.values)

    @property
    def low(self) -> float:
        return min(self.values)

    @property
    def high(self) -> float:
        return max(self.values)


@dataclass
class Comparison:
    change: float  # the median's relative change against the baseline's: +0.07 is 7% higher
    better: bool  # by more than 5%, every run beating every baseline run
    worse: bool  # by the same test, the other way


def compare(base: Metric, other: Metric, higher_is_better: bool) -> Comparison:
    change = other.median / base.median - 1.0
    shown = round(change, 3)  # as the table prints it: "+5.0%" is not more than 5%
    if higher_is_better:
        better = shown > THRESHOLD and other.low > base.high
        worse = shown < -THRESHOLD and other.high < base.low
    else:
        better = shown < -THRESHOLD and other.high < base.low
        worse = shown > THRESHOLD and other.low > base.high
    return Comparison(change, better, worse)


@dataclass
class Row:
    system: str
    label: str
    throughput: Metric | None
    cpu_us: Metric | None  # server CPU time per request, from the throughput runs
    p99_us: Metric | None
    runs: int  # valid runs of each measurement, the fewer of the two


def results_of(run_dir: Path, point_id: str) -> list[dict[str, Any]]:
    return [
        json.loads(path.read_text())
        for path in sorted((run_dir / "points" / point_id).glob("rep*/result.json"))
    ]


def valid(results: list[dict[str, Any]]) -> list[dict[str, Any]]:
    return [r for r in results if r.get("valid") and r.get("throughput_rps")]


def metric(values: list[float]) -> Metric | None:
    return Metric(values) if values else None


def load_rows(run_dir: Path) -> tuple[dict[str, Any], list[Row], float | None, float | None]:
    """The run's manifest, a row per system (coreshard sn first), coreshard sn's peak at depth 1
    and the rate the latency runs were offered."""
    manifest = json.loads((run_dir / "run.json").read_text())
    groups = manifest["settings"]["groups"]
    if "opt-throughput" not in groups or "opt-latency" not in groups:
        raise SystemExit(f"STOP: {run_dir.name} isn't a run of the opt profile (make bench-opt)")
    points = {p["id"]: p for p in manifest["points"]}
    systems = manifest["settings"]["systems"]
    throughput_ids = {points[i]["system"]: i for i in groups["opt-throughput"]}
    latency_ids = {
        points[i]["system"]: i for i in groups["opt-latency"] if points[i].get("load") is not None
    }
    peak_ids = [i for i in groups["opt-latency"] if points[i].get("load") is None]
    peak_runs = valid(results_of(run_dir, peak_ids[0])) if peak_ids else []
    peak = statistics.median(r["throughput_rps"] for r in peak_runs) if peak_runs else None
    offered: list[float] = []
    rows = []
    for system in sorted(throughput_ids, key=lambda s: (s != BASELINE, list(systems).index(s))):
        good = valid(results_of(run_dir, throughput_ids[system]))
        cpu = [
            sum((r.get("server_cpu") or {}).values()) / r["throughput_rps"] * 1e6
            for r in good
            if r.get("server_cpu")
        ]
        latency = valid(results_of(run_dir, latency_ids[system])) if system in latency_ids else []
        offered += [float(r["offered_rps"]) for r in latency if r.get("offered_rps")]
        p99 = [float(r["latency_us"]["p99"]) for r in latency if "p99" in r.get("latency_us", {})]
        rows.append(
            Row(
                system=system,
                label=systems[system].get("label", system),
                throughput=metric([float(r["throughput_rps"]) for r in good]),
                cpu_us=metric(cpu),
                p99_us=metric(p99),
                runs=min(len(good), len(p99)),
            )
        )
    return manifest, rows, peak, statistics.median(offered) if offered else None


def verdict(base: Row, row: Row, repeats: int) -> str:
    if row.runs < repeats or base.runs < repeats:
        return f"no: {min(row.runs, base.runs)} of {repeats} runs valid"
    assert base.throughput and row.throughput and base.p99_us and row.p99_us
    throughput = compare(base.throughput, row.throughput, higher_is_better=True)
    p99 = compare(base.p99_us, row.p99_us, higher_is_better=False)
    worse = [name for name, c in (("throughput", throughput), ("p99", p99)) if c.worse]
    if worse:
        return f"no: {' and '.join(worse)} worse"
    gains = [
        f"{name} {percent(c.change)}"
        for name, c in (("throughput", throughput), ("p99", p99))
        if c.better
    ]
    return f"**yes**: {', '.join(gains)}" if gains else "no: within the spread"


def percent(change: float) -> str:
    return f"{change:+.1%}".replace("-", "−")


def rate(value: float) -> str:
    return f"{value:,.0f}"


def micros(value: float) -> str:
    return f"{value:,.0f}" if value >= 100 else f"{value:.1f}"


def spread(m: Metric) -> str:
    return f"{(m.high - m.low) / m.median:.1%}"


def table(run_dir: Path) -> str:
    manifest, rows, peak, offered = load_rows(run_dir)
    repeats = int(manifest["settings"]["timing"]["repeats"])
    base = next((r for r in rows if r.system == BASELINE), None)
    if base is None or base.throughput is None or base.p99_us is None:
        return f"Run `{run_dir.name}` has no valid runs of {BASELINE}: nothing to compare with."
    load = f"{rate(offered)} requests/s" if offered else "70% of the peak"
    out = [
        f"Run `{run_dir.name}`, {repeats} runs of each, in one shuffled session. "
        "Throughput: memtier, pipeline depth 16, the headline configuration. "
        f"p99: coreshard-loadgen at {load}, 70% of coreshard sn's peak at depth 1"
        + (f" ({rate(peak)} requests/s)" if peak else "")
        + ", for every row. Medians, with the lowest and highest run. "
        f"coreshard sn's runs spread over {spread(base.throughput)} of their median in "
        f"throughput and {spread(base.p99_us)} in p99.",
        "",
        "| Change | Throughput (req/s) | Δ | p99 (µs) | Δ | Server CPU per request | Kept? |",
        "| --- | ---: | ---: | ---: | ---: | ---: | --- |",
    ]
    for row in rows:
        cells = [row.label if row.system != BASELINE else "none: coreshard sn as it is"]
        for m, show in ((row.throughput, rate), (row.p99_us, micros)):
            if m is None:
                cells += ["no valid run", ""]
                continue
            reference = base.throughput if show is rate else base.p99_us
            cells.append(f"{show(m.median)} ({show(m.low)}–{show(m.high)})")
            cells.append("" if row is base else percent(m.median / reference.median - 1.0))
        cells.append(f"{row.cpu_us.median:.2f} µs" if row.cpu_us else "")
        cells.append("baseline" if row is base else verdict(base, row, repeats))
        out.append("| " + " | ".join(cells) + " |")
    return "\n".join(out)


def latest_run() -> Path:
    runs = sorted(
        (p for p in (REPO_ROOT / "results/raw").glob("*-opt-*") if (p / "run.json").exists()),
        key=lambda p: p.name,
    )
    if not runs:
        raise SystemExit("STOP: no results/raw/*-opt-* run yet (make bench-opt)")
    return runs[-1]


def replace_block(text: str, name: str, body: str) -> tuple[str, bool]:
    """As bench/plot.py's: the text between <!-- generated:NAME --> and its closing marker."""
    pattern = re.compile(
        rf"(<!-- generated:{re.escape(name)} -->\n).*?(<!-- /generated:{re.escape(name)} -->)", re.S
    )
    if not pattern.search(text):
        return text, False
    return pattern.sub(lambda m: m.group(1) + body.rstrip() + "\n" + m.group(2), text), True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", nargs="?", type=Path, help="a run directory (results/raw/<id>)")
    parser.add_argument("--no-docs", action="store_true", help="leave docs/OPTIMISATIONS.md")
    args = parser.parse_args()
    run_dir = (args.run or latest_run()).resolve()
    body = table(run_dir)
    if not args.no_docs:
        text, found = replace_block(OPTIMISATIONS.read_text(), "optimisations", body)
        if not found:
            raise SystemExit("STOP: docs/OPTIMISATIONS.md has no block for optimisations")
        OPTIMISATIONS.write_text(text)
        print(f"updated {OPTIMISATIONS.relative_to(REPO_ROOT)}")
    print(body)
    return 0


if __name__ == "__main__":
    sys.exit(main())

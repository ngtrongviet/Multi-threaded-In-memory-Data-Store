#!/usr/bin/env python3
"""Figures and tables from one benchmark run (spec M6 task 6, §8 Figures).

    python3 bench/plot.py --latest all              # the newest run of profile "all"
    python3 bench/plot.py results/raw/<run-id>      # a given run
    python3 bench/plot.py --latest validate --out build/bench-validate --no-docs   # a check run
        [--out results/figures] [--no-docs]

Writes results/figures/F1-F5 as PNG (throughput against cores, latency against offered load,
throughput against Zipf skew, insert latency while a table grows, bytes per key) and
results/figures/summary.md, every table behind them. Unless --no-docs, the tables also replace
the generated blocks of docs/BENCHMARKS.md (between "<!-- generated:NAME -->" and
"<!-- /generated:NAME -->"), so the text and the figures always come from the same run. A figure
whose data the run lacks is skipped, and its block says so.

F6, the flame graph (results/figures/F6_flame.svg), comes from the newest profile run instead
(bench/profiling.py, make profile), drawn by FlameGraph's flamegraph.pl (~/tools/FlameGraph, or
set FLAMEGRAPH_DIR); that run's summary also fills docs/OPTIMISATIONS.md's profile block. Both
happen unless --no-docs, or with --profile-run.

Every point is the median of its valid repetitions, with bars from the lowest to the highest;
an invalid repetition (bench/run_matrix.py says why in its result.json) is left out and counted.
Needs matplotlib and PyYAML (bench/requirements.txt).
"""

from __future__ import annotations

import argparse
import gzip
import json
import math
import os
import re
import statistics
import subprocess
import sys
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.font_manager import FontProperties  # noqa: E402
from matplotlib.textpath import TextToPath  # noqa: E402
from matplotlib.ticker import FuncFormatter, LogLocator, MaxNLocator  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]
DOCS = REPO_ROOT / "docs/BENCHMARKS.md"
OPTIMISATIONS = REPO_ROOT / "docs/OPTIMISATIONS.md"
README = REPO_ROOT / "README.md"
NOTES = REPO_ROOT / "results/notes.md"

# One colour and one marker per system, in every figure (the categorical palette's first four
# slots, in their fixed order). The marker shapes and the direct labels keep the systems apart
# without colour.
STYLE = {
    "coreshard-sn": ("#257de0", "o"),
    "coreshard-locked": ("#f47230", "s"),
    "redis": ("#00b894", "^"),
    "redis-n": ("#f2a600", "D"),
}
SHORT = {  # for titles and line-end labels, where the legend's full names don't fit
    "coreshard-sn": "coreshard sn",
    "coreshard-locked": "coreshard locked",
    "redis": "Redis",
    "redis-n": "N × Redis",
}
TABLE_STYLE = {
    "Dict": ("#257de0", "o"),
    "std::unordered_map": ("#f47230", "s"),
    "absl::flat_hash_map": ("#00b894", "^"),
}
INK = "#191919"
SECONDARY = "#666666"
WIDTH_IN = 7.2  # a page width: GitHub shows the file at its column's width
NOTE_RIGHT_IN = 0.35  # the note stops this far from the right edge: savefig's tight box adds 0.1 in
TEXT_TO_PATH = TextToPath()


def apply_style() -> None:
    """Three sizes (titles and labels, legend and notes, ticks), open frames, a faint y grid,
    frameless legends, left-aligned regular titles."""
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "font.size": 10,
            "axes.titlesize": 10,
            "axes.labelsize": 10,
            "legend.fontsize": 9,
            "xtick.labelsize": 8,
            "ytick.labelsize": 8,
            "axes.titlelocation": "left",
            "axes.titleweight": "regular",
            "axes.titlepad": 10,
            "axes.spines.top": False,
            "axes.spines.right": False,
            "axes.edgecolor": "#c2c2c2",
            "axes.linewidth": 0.8,
            "axes.labelcolor": INK,
            "text.color": INK,
            "xtick.color": SECONDARY,
            "ytick.color": SECONDARY,
            "xtick.direction": "out",
            "ytick.direction": "out",
            "axes.grid": True,
            "axes.grid.axis": "y",
            "axes.axisbelow": True,
            "grid.color": "#e7e7e7",
            "grid.linewidth": 0.8,
            "legend.frameon": False,
            "lines.linewidth": 2,
            "lines.markersize": 7,
            "lines.solid_capstyle": "round",
            "savefig.dpi": 200,
            "savefig.bbox": "tight",
            "pdf.fonttype": 42,
        }
    )


# ---------------------------------------------------------------------------------------------
# The run's data.


@dataclass
class Summary:
    """One point over its valid repetitions."""

    n: int = 0
    invalid: int = 0
    median: float = 0.0
    low: float = 0.0
    high: float = 0.0
    cv: float | None = None  # coefficient of variation of the throughput
    # Latency percentiles over the valid repetitions, each as (median, lowest, highest).
    latency: dict[str, tuple[float, float, float]] = field(default_factory=dict)
    closed_latency: dict[str, tuple[float, float, float]] = field(default_factory=dict)  # memtier
    from_send: dict[str, tuple[float, float, float]] = field(default_factory=dict)  # from the send
    send_lag: dict[str, tuple[float, float, float]] = field(default_factory=dict)  # loadgen's own
    offered: float | None = None


@dataclass
class Run:
    path: Path
    manifest: dict[str, Any]
    points: dict[str, dict[str, Any]]  # id -> the point's fields
    summaries: dict[str, Summary]

    def find(self, **fields: Any) -> tuple[str, Summary] | None:
        """The point whose fields all match, if the run has it."""
        for point_id, point in self.points.items():
            if all(point.get(k) == v for k, v in fields.items()):
                return point_id, self.summaries[point_id]
        return None

    def label(self, system: str) -> str:
        label = self.manifest["settings"]["systems"][system]["label"]
        version = self.manifest["environment"]["versions"].get("redis-server", "")
        match = re.search(r"v=(\d+\.\d+\.\d+)", version)
        if system.startswith("redis") and match:
            label = label.replace("Redis", f"Redis {match.group(1)}", 1)
        return label


def summarize(results: list[dict[str, Any]]) -> Summary:
    valid = [r for r in results if r.get("valid") and r.get("throughput_rps")]
    summary = Summary(n=len(valid), invalid=len(results) - len(valid))
    if not valid:
        return summary
    rates = [float(r["throughput_rps"]) for r in valid]
    summary.median, summary.low, summary.high = statistics.median(rates), min(rates), max(rates)
    if len(rates) > 1:
        summary.cv = statistics.stdev(rates) / statistics.mean(rates)
    for key in ("p50", "p90", "p99", "p99.9", "max"):
        for name, target in (
            ("latency_us", summary.latency),
            ("closed_loop_latency_us", summary.closed_latency),
            ("latency_from_send_us", summary.from_send),
            ("send_lag_us", summary.send_lag),
        ):
            found = [float(r[name][key]) for r in valid if key in (r.get(name) or {})]
            if found:
                target[key] = (statistics.median(found), min(found), max(found))
    offered = [float(r["offered_rps"]) for r in valid if r.get("offered_rps")]
    summary.offered = statistics.median(offered) if offered else None
    return summary


def load_run(path: Path) -> Run:
    manifest = json.loads((path / "run.json").read_text())
    points = {p["id"]: p for p in manifest["points"]}
    summaries = {}
    for point_id in points:
        results = [
            json.loads(f.read_text())
            for f in sorted((path / "points" / point_id).glob("rep*/result.json"))
        ]
        summaries[point_id] = summarize(results)
    return Run(path, manifest, points, summaries)


def latest(profile: str) -> Path:
    """The newest run of `profile`: in results/raw, or in build/bench-runs for a check profile
    (quick, smoke, validate), whose runs never go into results/."""
    runs = sorted(
        (
            p
            for folder in ("results/raw", "build/bench-runs")
            for p in (REPO_ROOT / folder).glob(f"*-{profile}-*")
            if (p / "run.json").exists()
        ),
        key=lambda p: p.name,
    )
    if not runs:
        sys.exit(f"STOP: no run of profile {profile!r} in results/raw or build/bench-runs")
    return runs[-1]


# ---------------------------------------------------------------------------------------------
# Number formats and the layout every figure shares.


def si(value: float, unit: str = "") -> str:
    """1234567 -> '1.23M'."""
    for factor, suffix in ((1e9, "B"), (1e6, "M"), (1e3, "k")):
        if abs(value) >= factor:
            return f"{value / factor:.3g}{suffix}{unit}"
    return f"{value:.3g}{unit}"


def duration_us(value_us: float) -> str:
    """Microseconds in the unit that reads best: 850 ns, 42 µs, 1.3 ms, 2.6 s."""
    if value_us >= 1e6:
        return f"{value_us / 1e6:.3g} s"
    if value_us >= 1e3:
        return f"{value_us / 1e3:.3g} ms"
    if value_us >= 1:
        return f"{value_us:.3g} µs"
    return f"{value_us * 1e3:.3g} ns"


def rate_axis(ax: Any) -> None:
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: si(v) if v else "0"))


def log_time_axis(ax: Any) -> None:
    """Latency on a log axis in readable units: ticks at 1, 2 and 5 of each decade over a range
    of under three decades, at each power of ten over a wider one."""
    low, high = ax.get_ylim()
    decades = math.log10(high / max(low, 1e-9))
    subs = (1.0, 2.0, 5.0) if decades < 3 else (1.0, 3.0) if decades < 5 else (1.0,)
    ax.yaxis.set_major_locator(LogLocator(base=10, subs=subs))
    ax.yaxis.set_minor_locator(LogLocator(base=10, subs=()))
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: duration_us(v)))


@dataclass
class Layout:
    """A figure 7.2 in wide, cut into bands of fixed height from the top: the title, the cue,
    the plot, its x-axis, the legend and the note. Nothing in one band can collide with another."""

    fig: Any
    axes: list[Any]
    left: float  # the plot's left edge, as a fraction of the width
    legend_y: float
    note_y: float


def layout(
    plot_in: float,
    ncols: int = 1,
    legend: bool = True,
    left_in: float = 0.85,
    right_in: float = 1.3,
    wspace: float = 0.06,
) -> Layout:
    title_in, cue_in, xaxis_in, legend_in, note_in = 0.3, 0.3, 0.62, 0.32 if legend else 0.0, 0.5
    height = title_in + cue_in + plot_in + xaxis_in + legend_in + note_in
    fig = plt.figure(figsize=(WIDTH_IN, height))
    left, right = left_in / WIDTH_IN, 1 - right_in / WIDTH_IN
    bottom = (xaxis_in + legend_in + note_in) / height
    grid = fig.add_gridspec(
        1,
        ncols,
        left=left,
        right=right,
        bottom=bottom,
        top=bottom + plot_in / height,
        wspace=wspace,
    )
    axes: list[Any] = []
    for i in range(ncols):
        axes.append(fig.add_subplot(grid[0, i], sharey=axes[0] if axes else None))
        if i:
            axes[i].tick_params(labelleft=False)
    return Layout(fig, axes, left, (note_in + legend_in) / height, note_in / height)


def finish(
    frame: Layout,
    title: str,
    cue_text: str,
    note: str,
    legend_columns: int = 0,
    title_x: float | None = None,
) -> None:
    """The title above the cue, the cue above the plot's top-left corner (which direction is
    better, once per row of panels), the legend row and the note, each in its band. Without a
    legend the note moves up into the legend's band."""
    fig = frame.fig
    height = fig.get_figheight()
    x = frame.left if title_x is None else title_x
    fig.text(x, 1 - 0.06 / height, title, ha="left", va="top", fontsize=10)
    frame.axes[0].text(
        0.0,
        1.03,
        cue_text,
        transform=frame.axes[0].transAxes,
        ha="left",
        va="bottom",
        fontsize=9,
        color=SECONDARY,
    )
    note_top = frame.legend_y
    if legend_columns:
        handles, labels = frame.axes[0].get_legend_handles_labels()
        renderer = fig.canvas.get_renderer()
        while True:  # one row if it fits the figure's width, else half as many columns
            legend = fig.legend(
                handles,
                labels,
                loc="upper center",
                bbox_to_anchor=(0.5, frame.legend_y),
                ncols=legend_columns,
                handlelength=2.4,
            )
            box = legend.get_window_extent(renderer)
            if box.width <= fig.bbox.width or legend_columns == 1:
                break
            legend.remove()
            legend_columns = math.ceil(legend_columns / 2)
        note_top = min(frame.note_y, box.transformed(fig.transFigure.inverted()).y0)
    fig.text(
        frame.left,
        note_top - 0.02,
        wrap_text(note, (1 - frame.left) * WIDTH_IN - NOTE_RIGHT_IN, size=9),
        ha="left",
        va="top",
        fontsize=9,
        color=SECONDARY,
    )


def wrap_text(text: str, width_in: float, size: float) -> str:
    """Lines no wider than width_in at this font size, measured rather than guessed from a
    character count, so that the note stops short of the figure's edge whatever its words."""
    prop = FontProperties(size=size)

    def width(line: str) -> float:
        return TEXT_TO_PATH.get_text_width_height_descent(line, prop, ismath=False)[0] / 72

    lines: list[str] = []
    for word in text.split():
        if lines and width(f"{lines[-1]} {word}") <= width_in:
            lines[-1] += f" {word}"
        else:
            lines.append(word)
    return "\n".join(lines)


def end_labels(ax: Any, ends: list[tuple[float, float, str]]) -> bool:
    """Names at the right end of each line, in the right margin, if the ends sit far enough
    apart to read. Returns False, drawing nothing, if two would collide: nudged apart they
    would no longer sit on their lines, so a legend names them instead."""
    # Compared where they are drawn, in points, so that a log axis is judged as it looks.
    to_points = 72.0 / ax.figure.dpi
    ys = sorted(ax.transData.transform((x, y))[1] * to_points for x, y, _ in ends)
    if any(b - a < 1.5 * 9 for a, b in zip(ys, ys[1:], strict=False)):  # 1.5 lines of 9 pt
        return False
    for x, y, text in ends:
        ax.annotate(
            text,
            (x, y),
            xytext=(10, 0),
            textcoords="offset points",
            va="center",
            fontsize=9,
            annotation_clip=False,
        )
    return True


def dodge(count: int, step: float) -> list[float]:
    """x offsets that set `count` series side by side at each x, `step` apart (in x units), so
    that systems measuring nearly the same don't hide one another's markers."""
    return [(i - (count - 1) / 2) * step for i in range(count)]


def errorbar(
    ax: Any,
    xs: list[float],
    summaries: list[Summary],
    system: str,
    label: str,
    offset: float = 0.0,
) -> None:
    color, marker = STYLE[system]
    ax.errorbar(
        [x + offset for x in xs],
        [s.median for s in summaries],
        yerr=[[s.median - s.low for s in summaries], [s.high - s.median for s in summaries]],
        color=color,
        marker=marker,
        markersize=7,
        markeredgecolor=INK,
        markeredgewidth=0.6,
        elinewidth=1,
        capsize=3,
        label=label,
        zorder=3,
    )


def title_list(items: list[tuple[str, str]]) -> str:
    """(system, value) pairs for a title: "coreshard sn 1.2M, locked 1.1M, Redis 0.9M"."""
    out, said_coreshard = [], False
    for system, value in items:
        name = SHORT[system]
        if system.startswith("coreshard"):
            name = name if not said_coreshard else name.removeprefix("coreshard ")
            said_coreshard = True
        out.append(f"{name} {value}")
    return ", ".join(out)


def runs_note(run: Run, ids: list[str]) -> str:
    counts = sorted({run.summaries[i].n for i in ids})
    invalid = sum(run.summaries[i].invalid for i in ids)
    note = f"median of {'/'.join(map(str, counts))} runs"
    return note + (f" ({invalid} invalid left out)" if invalid else "")


def systems_note(run: Run, systems: list[str]) -> str:
    """What the short names on the lines stand for, from bench/matrix.yaml's notes."""
    notes = [run.manifest["settings"]["systems"][s].get("note") for s in systems]
    return "; ".join(note for note in notes if note)


# ---------------------------------------------------------------------------------------------
# Figures. Each returns (figure or None, Markdown for its generated block).


def figure_f1(run: Run) -> tuple[Any, str]:
    timing = run.manifest["settings"]["timing"]
    lines, ids, rows = [], [], []
    for system in STYLE:
        series = []
        for cores in (1, 2, 4):
            name = "redis" if system == "redis-n" and cores == 1 else system
            found = run.find(
                system=name, cores=cores, workload="B", distribution="uniform", pipeline=16
            )
            if found and found[1].n and any(p["system"] == system for p in run.points.values()):
                series.append((cores, found[1]))
                ids.append(found[0])
        if series:
            lines.append((system, series))
    if not lines:
        return None, "_No F1 data in this run._"
    frame = layout(2.6)
    ax = frame.axes[0]
    offsets = dict(zip((n for n, _ in lines), dodge(len(lines), 0.08), strict=True))
    for system, series in lines:
        errorbar(
            ax,
            [c for c, _ in series],
            [s for _, s in series],
            system,
            run.label(system),
            offsets[system],
        )
        base = series[0][1].median if series[0][0] == 1 else None
        for cores, s in series:
            efficiency = f"{s.median / (cores * base):.2f}" if base else "-"
            rows.append(
                f"| {run.label(system)} | {cores} | {s.median:,.0f} | "
                f"{s.low:,.0f} to {s.high:,.0f} | {efficiency} | {s.n} |"
            )
    ax.set_xticks([1, 2, 4])
    ax.set_xlim(0.8, 4.2)
    ax.set_ylim(bottom=0)
    ax.margins(y=0.08)
    rate_axis(ax)
    ax.set_xlabel("Server cores")
    ax.set_ylabel("Throughput (requests/s)")
    labelled = end_labels(
        ax, [(s[-1][0] + offsets[n], s[-1][1].median, SHORT[n]) for n, s in lines]
    )
    one_redis = any(n == "redis-n" and s[0][0] == 1 for n, s in lines)
    top_system, top = max(
        ((n, s[-1]) for n, s in lines), key=lambda item: (item[1][0], item[1][1].median)
    )
    finish(
        frame,
        f"At {top[0]} cores, {SHORT[top_system]} serves {si(top[1].median)} requests/s",
        "↑ higher = better",
        f"{systems_note(run, [n for n, _ in lines]) + '. ' if labelled else ''}"
        f"Workload B (95% GET, 5% SET) over {si(run.manifest['settings']['data']['keys'])} keys, "
        f"uniform; memtier, {run.points[ids[0]]['connections']} connections, pipeline 16; "
        f"{timing['measure_s']:g} s runs, {runs_note(run, ids)}; bars: lowest to highest"
        f"{'; at 1 core, N × Redis is one Redis, the same runs' if one_redis else ''}. "
        "Markers sit side by side at each core count.",
        legend_columns=0 if labelled else len(lines),
    )
    table = (
        "| System | Cores | Throughput (req/s, median) | Range | Scaling efficiency | Runs |\n"
        "| --- | --- | --- | --- | --- | --- |\n" + "\n".join(rows)
    )
    return frame.fig, table


def figure_f2(run: Run) -> tuple[Any, str]:
    systems = [s for s in STYLE if any(p["system"] == s and p["load"] for p in run.points.values())]
    if not systems:
        return None, "_No F2 data in this run._"
    cores = max(p["cores"] for p in run.points.values() if p["load"])
    load_levels = {p["load"] for p in run.points.values() if p["load"]}
    frame = layout(2.4, ncols=3, right_in=0.25, wspace=0.2)
    for ax in frame.axes[1:]:
        ax.sharex(frame.axes[0])
    rows, ids, p99_at_70 = [], [], []
    for system in systems:
        loads = sorted(
            (p["load"], pid) for pid, p in run.points.items() if p["system"] == system and p["load"]
        )
        series = [(load, run.summaries[pid]) for load, pid in loads if run.summaries[pid].n]
        ids += [pid for _, pid in loads]
        if not series:
            continue
        peak = run.summaries.get(run.points[loads[0][1]]["peak"], Summary())
        color, marker = STYLE[system]
        for ax, key in zip(frame.axes, ("p50", "p99", "p99.9"), strict=True):
            points = [
                (s.offered or s.median, s.latency[key]) for _, s in series if key in s.latency
            ]
            ax.errorbar(
                [x for x, _ in points],
                [med for _, (med, _, _) in points],
                yerr=[
                    [med - lo for _, (med, lo, _) in points],
                    [hi - med for _, (med, _, hi) in points],
                ],
                color=color,
                marker=marker,
                markersize=6,
                markeredgecolor=INK,
                markeredgewidth=0.6,
                elinewidth=1,
                capsize=2,
                label=run.label(system),
            )
        for load, s in series:
            latencies = " | ".join(
                duration_us(s.latency[k][0]) if k in s.latency else "-"
                for k in ("p50", "p99", "p99.9")
            )
            rows.append(
                f"| {run.label(system)} | {load:.0%} | {s.offered or 0:,.0f} | {s.median:,.0f} | "
                f"{latencies} | {s.n} |"
            )
            if abs(load - 0.7) < 1e-9 and "p99" in s.latency:
                p99_at_70.append((system, duration_us(s.latency["p99"][0])))
        rows.append(
            f"| {run.label(system)} | peak (closed loop, depth 1) | - | {peak.median:,.0f} | "
            f"- | - | - | {peak.n} |"
        )
    for ax, key in zip(frame.axes, ("p50", "p99", "p99.9"), strict=True):
        ax.set_yscale("log")
        ax.margins(x=0.06, y=0.12)
        ax.text(0.04, 0.95, key, transform=ax.transAxes, ha="left", va="top", fontsize=10)
    frame.axes[0].xaxis.set_major_locator(MaxNLocator(nbins=4))
    frame.axes[0].xaxis.set_major_formatter(FuncFormatter(lambda v, _: si(v) if v else "0"))
    frame.axes[0].set_xlim(left=0)
    frame.axes[1].set_xlabel("Offered load (requests/s)")
    log_time_axis(frame.axes[0])
    frame.axes[0].set_ylabel("Latency, open loop")
    title = (
        "p99 at 70% of each system's peak: " + title_list(p99_at_70)
        if p99_at_70
        else f"Latency against offered load at {cores} cores"
    )
    finish(
        frame,
        title,
        "↓ lower = better",
        f"{cores} server cores; workload B, uniform keys; coreshard-loadgen, open loop (Poisson), "
        "pipeline depth 1; latency from each request's intended send time. Loads: "
        f"{min(load_levels):.0%} to {max(load_levels):.0%} of each system's closed-loop peak at "
        f"depth 1; {runs_note(run, ids)}; "
        "bars: lowest to highest.",
        legend_columns=len(systems),
    )
    table = (
        "| System | Load | Offered (req/s) | Completed (req/s) | p50 | p99 | p99.9 | Runs |\n"
        "| --- | --- | --- | --- | --- | --- | --- | --- |\n" + "\n".join(rows)
    )
    return frame.fig, table


def figure_f3(run: Run) -> tuple[Any, str]:
    order = ["uniform", "zipf-0.9", "zipf-0.99"]
    names = {"uniform": "uniform", "zipf-0.9": "Zipf 0.9", "zipf-0.99": "Zipf 0.99"}
    lines, ids, rows = [], [], []
    cores = top_cores(
        run,
        lambda p: p["workload"] == "B" and p["pipeline"] == 16 and p["distribution"] != "uniform",
    )
    for system in STYLE:
        series = []
        for i, distribution in enumerate(order):
            found = run.find(
                system=system, cores=cores, workload="B", distribution=distribution, pipeline=16
            )
            if found and found[1].n:
                series.append((i, found[1]))
                ids.append(found[0])
        if any(i > 0 for i, _ in series):
            lines.append((system, series))
    if not lines:
        return None, "_No F3 data in this run._"
    frame = layout(2.6)
    ax = frame.axes[0]
    changes = []
    offsets = dict(zip((n for n, _ in lines), dodge(len(lines), 0.06), strict=True))
    for system, series in lines:
        errorbar(
            ax,
            [i for i, _ in series],
            [s for _, s in series],
            system,
            run.label(system),
            offsets[system],
        )
        if series[0][0] == 0:
            changes.append((system, f"{series[-1][1].median / series[0][1].median - 1:+.0%}"))
        for i, s in series:
            rows.append(
                f"| {run.label(system)} | {names[order[i]]} | {s.median:,.0f} | "
                f"{s.low:,.0f} to {s.high:,.0f} | {s.n} |"
            )
    ax.set_xticks(range(len(order)), [names[d] for d in order])
    ax.set_xlim(-0.25, len(order) - 0.75)
    ax.set_ylim(bottom=0)
    ax.margins(y=0.08)
    rate_axis(ax)
    ax.set_xlabel("Key distribution (skew grows to the right)")
    ax.set_ylabel("Throughput (requests/s)")
    labelled = end_labels(
        ax, [(s[-1][0] + offsets[n], s[-1][1].median, SHORT[n]) for n, s in lines]
    )
    finish(
        frame,
        f"Zipf 0.99 against uniform keys at {cores} cores: " + title_list(changes),
        "↑ higher = better",
        f"{systems_note(run, [n for n, _ in lines]) + '. ' if labelled else ''}"
        f"Workload B; memtier, pipeline 16, Zipf from memtier's --key-zipf-exp; "
        f"{runs_note(run, ids)}; bars: lowest to highest. Markers sit side by side at each "
        "distribution.",
        legend_columns=0 if labelled else len(lines),
    )
    table = (
        "| System | Keys | Throughput (req/s, median) | Range | Runs |\n"
        "| --- | --- | --- | --- | --- |\n" + "\n".join(rows)
    )
    return frame.fig, table


def figure_f4(run: Run) -> tuple[Any, str]:
    path = run.path / "micro/dict_bench.json"
    if not path.exists():
        return None, "_No F4 data in this run (the micro group didn't run)._"
    keys = ("p50_ns", "p99_ns", "p99.9_ns", "max_ns")
    tables = {}
    for bench in json.loads(path.read_text())["benchmarks"]:
        if bench["name"].startswith("Growth/"):
            tables[bench["name"].split("/")[1]] = [float(bench[k]) / 1e3 for k in keys]  # in µs
    if not tables:
        return None, "_dict_bench.json has no Growth results._"
    frame = layout(2.6)
    ax = frame.axes[0]
    offsets = dict(zip(tables, dodge(len(tables), 0.08), strict=True))
    for name, values in tables.items():
        color, marker = TABLE_STYLE.get(name, ("#6a4ce2", "v"))
        ax.plot(
            [i + offsets[name] for i in range(len(keys))],
            values,
            color=color,
            marker=marker,
            markeredgecolor=INK,
            markeredgewidth=0.6,
            label=name,
        )
    ax.set_yscale("log")
    ax.set_xticks(range(len(keys)), ["p50", "p99", "p99.9", "max"])
    ax.set_xlim(-0.25, len(keys) - 0.75)
    ax.margins(y=0.1)
    log_time_axis(ax)
    ax.set_xlabel("Percentile of insert latency")
    ax.set_ylabel("Insert latency")
    labelled = end_labels(ax, [(len(keys) - 1 + offsets[n], v[-1], n) for n, v in tables.items()])
    short = {"std::unordered_map": "std", "absl::flat_hash_map": "absl"}
    worst = ", ".join(f"{short.get(n, n)} {duration_us(v[-1])}" for n, v in tables.items())
    finish(
        frame,
        f"Worst insert while growing to 10M keys: {worst}",
        "↓ lower = better",
        "dict_bench Growth: 10M inserts into an empty table, every insert timed with "
        "HdrHistogram; one run per table, pinned to one CPU; every table hashes with XXH3. "
        "Markers sit side by side at each percentile.",
        legend_columns=0 if labelled else len(tables),
    )
    rows = [
        f"| {n} | " + " | ".join(duration_us(v) for v in values) + " |"
        for n, values in tables.items()
    ]
    table = "| Table | p50 | p99 | p99.9 | max |\n| --- | --- | --- | --- | --- |\n" + "\n".join(
        rows
    )
    return frame.fig, table


def figure_f5(run: Run) -> tuple[Any, str]:
    path = run.path / "micro/memory_per_key.json"
    if not path.exists():
        return None, "_No F5 data in this run (the micro group didn't run)._"
    rows_in = json.loads(path.read_text())
    bars = []
    for row in rows_in:
        redis = row["name"].startswith("Redis")
        name = row["name"] if redis else "coreshard"  # "Redis 8.12.2"; coreshard's carries args
        system = "redis" if redis else "coreshard-sn"
        bars.append((f"{name} (RSS)", row["rss_bytes"] / row["keys"], system))
        if row.get("used_memory"):
            bars.append((f"{name} (used_memory)", row["used_memory"] / row["keys"], system))
    frame = layout(0.42 * len(bars), legend=False, left_in=2.2, right_in=0.4)
    ax = frame.axes[0]
    ax.grid(axis="y", visible=False)
    ax.grid(axis="x", visible=True)
    for i, (_, value, system) in enumerate(reversed(bars)):
        color, marker = STYLE[system]
        ax.hlines(i, 0, value, color="#c2c2c2", linewidth=1.5, zorder=2)
        ax.plot(
            [value],
            [i],
            marker=marker,
            color=color,
            markeredgecolor=INK,
            markeredgewidth=0.6,
            markersize=8,
            linestyle="none",
            zorder=3,
        )
        ax.annotate(
            f"{value:.0f} B",
            (value, i),
            xytext=(9, 0),
            textcoords="offset points",
            va="center",
            fontsize=9,
        )
    ax.set_yticks(range(len(bars)), [name for name, _, _ in reversed(bars)])
    ax.tick_params(axis="y", labelsize=9, length=0)
    ax.set_ylim(-0.6, len(bars) - 0.4)
    ax.set_xlim(0, max(v for _, v, _ in bars) * 1.22)
    ax.set_xlabel("Bytes per key")
    keys = rows_in[0]["keys"]
    summary = ", ".join(
        f"{n.removesuffix(' (RSS)')} {v:.0f} B" for n, v, _ in bars if n.endswith("(RSS)")
    )
    finish(
        frame,
        f"Resident memory per key at {si(keys)} keys: {summary}",
        "← lower = better",
        f"{si(keys)} keys of 14 bytes with {rows_in[0]['value_size']}-byte values, loaded with "
        "pipelined MSET; one run of each (bench/memory_per_key.py). used_memory leaves out the "
        "allocator's fragmentation; RSS includes it.",
        title_x=0.01,
    )
    rows = [f"| {name} | {value:.0f} |" for name, value, _ in bars]
    return frame.fig, "| Server and measure | Bytes per key |\n| --- | --- |\n" + "\n".join(rows)


# ---------------------------------------------------------------------------------------------
# Tables without a figure.


def top_cores(run: Run, keep: Callable[[dict[str, Any]], bool]) -> int:
    """The most server cores among the points that keep accepts: a figure at one core count sits
    at the widest its group measured (4 on the reference machine, whatever the matrix says)."""
    return max((p["cores"] for p in run.points.values() if keep(p)), default=4)


def table_hop(run: Run) -> str:
    rows = []
    measured = {
        p["cores"]
        for p in run.points.values()
        if p["workload"] in ("C", "M") and p["pipeline"] == 16
    }
    for system in STYLE:
        for cores in sorted(measured):
            get = run.find(
                system=system, cores=cores, workload="C", distribution="uniform", pipeline=16
            )
            mget = run.find(
                system=system, cores=cores, workload="M", distribution="uniform", pipeline=16
            )
            if not (get and mget and get[1].n and mget[1].n):
                continue
            keys_ratio = mget[1].median * 10 / get[1].median
            rows.append(
                f"| {run.label(system)} | {cores} | {get[1].median:,.0f} | {mget[1].median:,.0f} | "
                f"{mget[1].median * 10:,.0f} | {keys_ratio:.2f} |"
            )
    if not rows:
        return "_No hop-cost data in this run._"
    return (
        "| System | Cores | GET (req/s) | MGET of 10 (req/s) | MGET keys/s "
        "| MGET keys/s ÷ GET keys/s |\n"
        "| --- | --- | --- | --- | --- | --- |\n" + "\n".join(rows)
    )


def table_validation(run: Run) -> str:
    memtier = run.find(tool="memtier-rate")
    loadgen = run.find(tool="loadgen", rate=1000.0) or next(
        (
            (pid, run.summaries[pid])
            for pid, p in run.points.items()
            if p["tool"] == "loadgen" and p["rate"]
        ),
        None,
    )
    if not (memtier and loadgen and memtier[1].n and loadgen[1].n):
        return "_No validation data in this run._"
    m = memtier[1].closed_latency.get("p50")
    lg = loadgen[1].latency.get("p50")
    sent = loadgen[1].from_send.get("p50")  # absent in runs from before 26 Dec 2026
    lag = loadgen[1].send_lag.get("p50")
    if not (m and lg):
        return "_The validation runs have no p50._"

    def row(tool: str, clock: str, p50: tuple[float, float, float], n: int) -> str:
        return (
            f"| {tool} | {clock} | {duration_us(p50[0])} | "
            f"{duration_us(p50[1])} to {duration_us(p50[2])} | {n} |"
        )

    n_m, n_lg = memtier[1].n, loadgen[1].n
    rows = [row("memtier, --rate-limiting", "its send", m, n_m)]
    if sent:
        rows.append(row("coreshard-loadgen, open loop", "its send", sent, n_lg))
    rows.append(row("coreshard-loadgen, open loop", "the intended send (F2's clock)", lg, n_lg))
    compared = sent or lg
    difference = compared[0] / m[0] - 1
    verdict = (
        "the two agree within 10%"
        if abs(difference) <= 0.10
        else "the medians are more than 10% apart"
    )
    rate = run.points[loadgen[0]]["rate"]
    sentence = (
        f"At {rate:,.0f} requests/s, {'both timed from the send, ' if sent else ''}{verdict}: "
        f"coreshard-loadgen's p50 is {abs(difference):.1%} "
        f"{'below' if difference < 0 else 'above'} memtier's. memtier's own runs ranged from "
        f"{duration_us(m[1])} to {duration_us(m[2])}, coreshard-loadgen's from "
        f"{duration_us(compared[1])} to {duration_us(compared[2])}."
    )
    if sent and lag is not None:
        sentence += (
            " F2's clock starts at the intended send instead, so it also counts "
            f"coreshard-loadgen's own send lag (p50 {duration_us(lag[0])} here)."
        )
    elif not sent:
        sentence += (
            " This run's coreshard-loadgen didn't time requests from the send, so the two numbers"
            " come from different clocks."
        )
    return (
        "| Tool | Clock starts at | p50 at the same low load (median) | Range over runs | Runs |\n"
        "| --- | --- | --- | --- | --- |\n" + "\n".join(rows) + f"\n\n{sentence}"
    )


def table_headline(run: Run) -> str:
    headline = {
        "system": "coreshard-sn",
        "workload": "B",
        "distribution": "uniform",
        "pipeline": 16,
    }
    cores = top_cores(run, lambda p: all(p[k] == v for k, v in headline.items()))
    found = run.find(cores=cores, **headline)
    if not found or found[1].cv is None:
        return "_No repeated headline runs in this run._"
    s = found[1]
    verdict = (
        "under 5%: repeatable" if s.cv < 0.05 else "5% or more: too noisy, see the method's caveats"
    )
    return (
        f"coreshard sn, {cores} cores, workload B (the F1 headline): {s.median:,.0f} requests/s "
        "median over "
        f"{s.n} runs, coefficient of variation {s.cv:.1%} ({verdict})."
    )


def table_runs(run: Run) -> str:
    total = sum(s.n + s.invalid for s in run.summaries.values())
    invalid = sum(s.invalid for s in run.summaries.values())
    env = run.manifest["environment"]
    tools = env["versions"]
    versions = "; ".join(
        [
            tools[k]
            for k in ("coreshard-server", "memtier_benchmark", "redis-server")
            if tools.get(k)
        ]
        + [f"Python {tools.get('python', '?')}, PyYAML {tools.get('pyyaml', '?')}"]
    )
    return (
        f"Run `{run.path.name}` (profile `{run.manifest['profile']}`, commit `{env['git_sha'][:7]}`"
        f"{', uncommitted changes' if env.get('git_dirty') else ''}): {total} repetitions, "
        f"{invalid} invalid after retries. Versions: {versions}."
    )


# ---------------------------------------------------------------------------------------------
# README.md's results (spec §10): the headline and one row per system, from F1's and F2's points.


def readme_blocks(run: Run) -> dict[str, str]:
    """The README's headline sentence and its table: each system's peak throughput at F1's
    headline configuration, and its p99 at 70% of its own peak, as F2 measured it."""
    headline = {"workload": "B", "distribution": "uniform", "pipeline": 16}
    cores = top_cores(run, lambda p: all(p[k] == v for k, v in headline.items()))
    rows = []
    for system in STYLE:
        name = "redis" if system == "redis-n" and cores == 1 else system
        peak = run.find(system=name, cores=cores, **headline)
        if not (peak and peak[1].n):
            continue
        at_70 = next(
            (
                run.summaries[pid]
                for pid, p in run.points.items()
                if p["system"] == system and p["load"] and abs(p["load"] - 0.7) < 1e-9
            ),
            None,
        )
        rows.append((system, peak[1], at_70 if at_70 and "p99" in at_70.latency else None))
    if not rows:
        none = "_No headline runs in this run._"
        return {"readme-headline": none, "readme-results": none}
    rows.sort(key=lambda row: -row[1].median)
    version = re.search(
        r"v=(\d+\.\d+\.\d+)", run.manifest["environment"]["versions"].get("redis-server", "")
    )
    short = dict(SHORT)
    short["redis"] = f"Redis{' ' + version.group(1) if version else ''} with I/O threads"
    data = run.manifest["settings"]["data"]
    top_system, top, _ = rows[0]
    redis = next((s for name, s, _ in rows if name == "redis"), None)
    versus = (
        f", {top.median / redis.median:.2f} times {short['redis']} ({si(redis.median)})"
        if redis and top_system != "redis"
        else ""
    )
    others = [
        f"{short[name]} {si(s.median)}"
        for name, s, _ in rows[1:]
        if not (name == "redis" and versus)
    ]
    sentence = (
        f"With {cores} server cores on workload B (95% GET, 5% SET over {si(data['keys'])} keys), "
        f"{short[top_system]} serves {si(top.median)} requests/s{versus}"
        + (f"; {', '.join(others)}" if others else "")
        + f" (medians of {top.n} runs, run `{run.path.name}`)."
    )
    lines = [
        "| System | Peak throughput (req/s) | p99 at 70% load | 70% load (req/s) |",
        "| --- | ---: | ---: | ---: |",
    ]
    for name, s, at_70 in rows:
        if at_70 is None:
            lines.append(f"| {run.label(name)} | {s.median:,.0f} | - | - |")
        else:
            lines.append(
                f"| {run.label(name)} | {s.median:,.0f} | {duration_us(at_70.latency['p99'][0])} | "
                f"{at_70.offered or 0:,.0f} |"
            )
    latency_cores = max((p["cores"] for p in run.points.values() if p["load"]), default=cores)
    caption = (
        f"Run `{run.path.name}`. Peak: memtier, closed loop, pipeline depth 16, {cores} server "
        f"cores, workload B over {si(data['keys'])} uniformly chosen keys, the median of each "
        f"system's runs (F1). p99: coreshard-loadgen, open loop at depth 1 on {latency_cores} "
        "server cores, at 70% of each system's own closed-loop peak at depth 1, timed from each "
        "request's intended send (F2)."
    )
    if any(at_70 is None for _, _, at_70 in rows):
        caption += " A dash: no latency runs; F2 compares the other systems."
    return {"readme-headline": sentence, "readme-results": "\n".join(lines) + "\n\n" + caption}


# ---------------------------------------------------------------------------------------------
# F6: the flame graph of a profile run (bench/profiling.py).


def latest_profile() -> Path | None:
    runs = sorted(
        (
            p
            for p in (REPO_ROOT / "results/raw").glob("*-profile-*")
            if (p / "profile.json").exists()
        ),
        key=lambda p: p.name,
    )
    return runs[-1] if runs else None


def figure_f6(profile_dir: Path, out: Path) -> str:
    """Draws F6 with flamegraph.pl and returns F6's block: the figure and a line on its run."""
    profile = json.loads((profile_dir / "profile.json").read_text())
    folded = profile_dir / "perf.folded.gz"
    script = (
        Path(os.environ.get("FLAMEGRAPH_DIR", Path.home() / "tools/FlameGraph")).expanduser()
        / "flamegraph.pl"
    )
    manifest = json.loads((profile_dir / "run.json").read_text())
    seconds = manifest["settings"]["perf_seconds"]
    hertz = manifest["settings"]["frequency_hz"]
    import profiling  # bench/profiling.py: what its counts are

    cpu_s = profiling.cpu_ns(profile) / 1e9
    about = (
        f"Run `{profile_dir.name}`: {profile['point']}, "
        f"{profile.get('throughput_rps', 0):,.0f} requests/s while perf sampled every server "
        f"thread at {hertz} Hz for {seconds:g} s ({cpu_s:.1f} s of CPU time). Each box is a "
        "function, as wide as its share of the CPU time, above the function that called it; "
        "kernel functions end in `_[k]`. The analysis is in "
        "[OPTIMISATIONS.md]({docs}/OPTIMISATIONS.md)."
    )
    if not folded.exists() or not cpu_s:
        return f"No flame graph: run `{profile_dir.name}` has no samples."
    target = out / "F6_flame.svg"
    if not script.is_file():
        print(f"F6: no {script} (set FLAMEGRAPH_DIR): {target.name} left as it is")
        return f"![F6]({{figures}}/{target.name})\n\n{about}"
    title = "coreshard sn, 4 shards, workload B, memtier pipeline 16: where the CPU time goes"
    command = [
        "perl",
        str(script),
        "--title",
        title,
        "--subtitle",
        f"run {profile_dir.name}, perf -F {hertz} -e cpu-clock -g, {seconds:g} s",
        "--width",
        "1200",
        "--minwidth",
        "0.5",
        "--countname",
        "ns",  # stackcollapse-perf.pl sums cpu-clock's sample periods: nanoseconds
        "--hash",  # colours from the function names, not random: the same SVG every time
    ]
    # flamegraph.pl reads the stacks themselves: a GzipFile's fileno() is the compressed file's.
    drawn = subprocess.run(
        command, input=gzip.decompress(folded.read_bytes()), capture_output=True, check=False
    )
    if drawn.returncode != 0 or not drawn.stdout:
        error = drawn.stderr.decode(errors="replace").strip().splitlines()[-3:]
        raise SystemExit(f"F6: flamegraph.pl failed (exit {drawn.returncode}): {' / '.join(error)}")
    target.write_bytes(drawn.stdout)
    print(f"wrote {target}")
    return f"![F6]({{figures}}/{target.name})\n\n{about}"


def table_profile(profile_dir: Path) -> str:
    import profiling  # bench/profiling.py: the same summary its run printed

    manifest = json.loads((profile_dir / "run.json").read_text())
    return profiling.report(
        json.loads((profile_dir / "profile.json").read_text()),
        perf_seconds=manifest["settings"]["perf_seconds"],
    )


# ---------------------------------------------------------------------------------------------


M6_NOTES_HEADING = """## M6: the CV numbers (memtier, workload B, uniform keys)

Spec M6 task 1, due 11 Jan: closed-loop throughput, 5 runs each, coreshard in both modes on 1,
2 and 4 cores and Redis with io-threads 1 and 4. Each entry is `make bench-cv`'s F1 table, written
by `bench/plot.py --notes` from the run named in its heading. From M6 on, every number comes from
`bench/run_matrix.py` and is kept in `results/raw/<run-id>/`; `docs/BENCHMARKS.md` holds the full
results.
"""


def replace_block(text: str, name: str, body: str) -> tuple[str, bool]:
    pattern = re.compile(
        rf"(<!-- generated:{re.escape(name)} -->\n).*?(<!-- /generated:{re.escape(name)} -->)", re.S
    )
    if not pattern.search(text):
        return text, False
    return pattern.sub(lambda m: m.group(1) + body.rstrip() + "\n" + m.group(2), text), True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", nargs="?", type=Path, help="a run directory (results/raw/<id>)")
    parser.add_argument("--latest", metavar="PROFILE", help="the newest run of this profile")
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "results/figures")
    parser.add_argument("--no-docs", action="store_true", help="leave docs/BENCHMARKS.md alone")
    parser.add_argument(
        "--notes",
        action="store_true",
        help="append the F1 table to results/notes.md (make bench-cv)",
    )
    parser.add_argument(
        "--profile-run",
        type=Path,
        help="the profile run for F6 (default: the newest in results/raw; skipped with --no-docs)",
    )
    args = parser.parse_args()
    if args.run is None and args.latest is None:
        parser.error("give a run directory or --latest PROFILE")
    run = load_run((args.run or latest(args.latest)).resolve())
    apply_style()
    args.out.mkdir(parents=True, exist_ok=True)

    blocks: dict[str, str] = {"run": table_runs(run)}
    names = {
        "F1": "F1_throughput_vs_cores.png",
        "F2": "F2_latency_vs_load.png",
        "F3": "F3_throughput_vs_zipf.png",
        "F4": "F4_growth_latency.png",
        "F5": "F5_memory_per_key.png",
    }
    for key, make in (
        ("F1", figure_f1),
        ("F2", figure_f2),
        ("F3", figure_f3),
        ("F4", figure_f4),
        ("F5", figure_f5),
    ):
        fig, table = make(run)
        if fig is not None:
            fig.savefig(args.out / names[key])
            plt.close(fig)
            print(f"wrote {args.out / names[key]}")
            table = f"![{key}]({{figures}}/{names[key]})\n\n{table}"
        blocks[key] = table
    blocks["hop"] = table_hop(run)
    blocks["validation"] = table_validation(run)
    blocks["headline"] = table_headline(run)
    profile_dir = args.profile_run or (None if args.no_docs else latest_profile())
    optimisation_blocks: dict[str, str] = {}
    if profile_dir is not None:
        blocks["F6"] = figure_f6(profile_dir.resolve(), args.out)
        optimisation_blocks["profile"] = table_profile(profile_dir.resolve())
        blocks["profile"] = optimisation_blocks["profile"]

    summary = "\n\n".join(
        f"## {name}\n\n{body.replace('{figures}', '.').replace('{docs}', '../../docs')}"
        for name, body in blocks.items()
    )
    (args.out / "summary.md").write_text(f"# Benchmark summary\n\n{summary}\n")
    print(f"wrote {args.out / 'summary.md'}")
    if not args.no_docs:
        text = DOCS.read_text()
        missing = []
        for name, body in blocks.items():
            if name in optimisation_blocks:
                continue  # docs/OPTIMISATIONS.md's, below
            body = body.replace("{figures}", "../results/figures").replace("{docs}", ".")
            text, found = replace_block(text, name, body)
            if not found:
                missing.append(name)
        DOCS.write_text(text)
        print(
            f"updated {DOCS.relative_to(REPO_ROOT)}"
            + (f" (no block for {', '.join(missing)})" if missing else "")
        )
        if README.exists():
            text = README.read_text()
            for name, body in readme_blocks(run).items():
                text, found = replace_block(text, name, body)
                if not found:
                    print(f"README.md has no block for {name}")
            README.write_text(text)
            print("updated README.md")
        if optimisation_blocks and OPTIMISATIONS.exists():
            text = OPTIMISATIONS.read_text()
            for name, body in optimisation_blocks.items():
                text, found = replace_block(text, name, body)
                if not found:
                    print(f"{OPTIMISATIONS.relative_to(REPO_ROOT)} has no block for {name}")
            OPTIMISATIONS.write_text(text)
            print(f"updated {OPTIMISATIONS.relative_to(REPO_ROOT)}")
    if args.notes:
        entry = (
            f"\n### {run.manifest.get('started', '')[:10]}, run `{run.path.name}`\n\n"
            f"{blocks['F1'].split(chr(10) + chr(10), 1)[-1]}\n\n{blocks['headline']}\n"
        )
        text = NOTES.read_text()
        if "\n## M6" not in text:
            text = text.rstrip("\n") + "\n\n" + M6_NOTES_HEADING
        NOTES.write_text(text.rstrip("\n") + "\n" + entry)
        print(f"appended the F1 table to {NOTES.relative_to(REPO_ROOT)}")
    print(blocks["headline"])
    print(blocks["validation"].splitlines()[-1])
    return 0


if __name__ == "__main__":
    sys.exit(main())

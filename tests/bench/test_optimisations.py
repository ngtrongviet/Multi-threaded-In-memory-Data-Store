"""Unit tests for bench/optimisations.py: the keep rule and the table, on a made-up opt run.

    python3 -m unittest discover -s tests/bench -v

Python's standard library is enough.
"""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))

import optimisations as opt  # noqa: E402

PEAK = "coreshard-sn.c4.B.uniform.memtier.p1.t8x32"


def throughput_id(system: str) -> str:
    return f"{system}.c4.B.uniform.memtier.p16.t8x32"


def latency_id(system: str) -> str:
    return f"{system}.c4.B.uniform.loadgen.p1.t8x32.load070"


def make_run(root: Path, numbers: dict[str, tuple[list[float], list[float]]]) -> Path:
    """A run directory as bench/run_matrix.py writes one: for each system, its five throughputs
    and five p99s; every run's server threads together use 3.5 CPUs."""
    run = root / "20270101-000000-opt-abcdef0"
    systems = {name: {"kind": "coreshard", "mode": "sn", "label": name} for name in numbers}
    points = [{"id": PEAK, "system": "coreshard-sn", "load": None}]
    for system in numbers:
        points.append({"id": throughput_id(system), "system": system, "load": None})
        points.append({"id": latency_id(system), "system": system, "load": 0.7})
    groups = {
        "opt-throughput": [throughput_id(s) for s in numbers],
        "opt-latency": [PEAK] + [latency_id(s) for s in numbers],
    }
    manifest = {
        "profile": "opt",
        "settings": {"timing": {"repeats": 5}, "groups": groups, "systems": systems},
        "points": points,
    }
    run.mkdir(parents=True)
    (run / "run.json").write_text(json.dumps(manifest))

    def write(point_id: str, rep: int, result: dict) -> None:
        rep_dir = run / "points" / point_id / f"rep{rep}"
        rep_dir.mkdir(parents=True)
        (rep_dir / "result.json").write_text(json.dumps({"valid": True, **result}))

    for rep in range(1, 6):
        write(PEAK, rep, {"throughput_rps": 400_000.0})
    for system, (rates, p99s) in numbers.items():
        for rep, (rps, p99) in enumerate(zip(rates, p99s, strict=True), start=1):
            server = {"t/1": 0.9, "t/2": 0.9, "t/3": 0.85, "t/4": 0.85}
            write(throughput_id(system), rep, {"throughput_rps": rps, "server_cpu": server})
            write(
                latency_id(system),
                rep,
                {"throughput_rps": 280_000.0, "offered_rps": 280_000.0, "latency_us": {"p99": p99}},
            )
    return run


BASE = ([700e3, 705e3, 710e3, 715e3, 720e3], [200.0, 205.0, 210.0, 215.0, 220.0])


class KeepRuleTest(unittest.TestCase):
    def test_more_than_five_percent_and_clear_of_the_spread_is_kept(self) -> None:
        base, better = opt.Metric([100, 101, 102, 103, 104]), opt.Metric([108, 109, 110, 111, 112])
        result = opt.compare(base, better, higher_is_better=True)
        self.assertTrue(result.better)
        self.assertFalse(result.worse)
        self.assertAlmostEqual(result.change, 110 / 102 - 1)

    def test_a_gain_inside_the_spread_is_not(self) -> None:
        base = opt.Metric([90, 100, 102, 104, 120])  # one run as high as the change's best
        other = opt.Metric([105, 107, 108, 110, 118])
        self.assertFalse(opt.compare(base, other, higher_is_better=True).better)

    def test_five_percent_exactly_is_not_more_than_five(self) -> None:
        base, other = opt.Metric([100.0] * 5), opt.Metric([105.0] * 5)
        self.assertFalse(opt.compare(base, other, higher_is_better=True).better)

    def test_for_latency_lower_is_better(self) -> None:
        base, lower = opt.Metric([200, 210, 220, 230, 240]), opt.Metric([150, 160, 170, 180, 190])
        self.assertTrue(opt.compare(base, lower, higher_is_better=False).better)
        self.assertTrue(opt.compare(lower, base, higher_is_better=False).worse)


class TableTest(unittest.TestCase):
    def test_each_candidate_gets_its_verdict(self) -> None:
        numbers = {
            "coreshard-sn": BASE,
            "faster": ([780e3, 785e3, 790e3, 795e3, 800e3], BASE[1]),
            "noise": ([705e3, 712e3, 718e3, 722e3, 730e3], BASE[1]),
            "laggy": ([780e3, 785e3, 790e3, 795e3, 800e3], [300.0, 310, 320, 330, 340]),
            "tail": (BASE[0], [150.0, 155, 160, 165, 170]),
        }
        with tempfile.TemporaryDirectory() as tmp:
            text = opt.table(make_run(Path(tmp), numbers))
        lines = {line.split(" | ")[0].lstrip("| "): line for line in text.splitlines()}
        self.assertIn("baseline", lines["none: coreshard sn as it is"])
        self.assertIn("710,000 (700,000–720,000)", lines["none: coreshard sn as it is"])
        self.assertIn("**yes**: throughput +11.3%", lines["faster"])
        self.assertIn("no: within the spread", lines["noise"])
        self.assertIn("no: p99 worse", lines["laggy"])
        self.assertIn("**yes**: p99 −23.8%", lines["tail"])
        self.assertIn("280,000 requests/s", text)
        self.assertIn("(400,000 requests/s)", text)
        self.assertIn("spread over 2.8% of their median in throughput and 9.5% in p99", text)
        # 3.5 CPUs over 710,000 requests/s
        self.assertIn("| 4.93 µs |", lines["none: coreshard sn as it is"])

    def test_too_few_valid_runs_are_never_kept(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            run = make_run(Path(tmp), {"coreshard-sn": BASE, "flaky": BASE})
            rep = run / "points" / throughput_id("flaky") / "rep3" / "result.json"
            rep.write_text(json.dumps({"valid": False, "throughput_rps": 1.0}))
            text = opt.table(run)
        self.assertIn("no: 4 of 5 runs valid", text)

    def test_writes_its_block_and_nothing_else(self) -> None:
        doc = (
            "intro\n<!-- generated:optimisations -->\nold\n<!-- /generated:optimisations -->\nend\n"
        )
        text, found = opt.replace_block(doc, "optimisations", "new table\n")
        self.assertTrue(found)
        self.assertEqual(
            text,
            "intro\n<!-- generated:optimisations -->\nnew table\n"
            "<!-- /generated:optimisations -->\nend\n",
        )


if __name__ == "__main__":
    unittest.main()

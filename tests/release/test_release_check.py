"""Unit tests for tests/release/release_check.py: what it reads from the tools' output and what it
writes into the docs.

    python3 -m unittest discover -s tests/release -v

Python's standard library is enough.
"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import release_check as rc  # noqa: E402

# The end of a libFuzzer run with -print_final_stats=1, as M1's 10-minute run printed it.
FUZZ_LOG = """\
INFO: Seed: 1234
INFO: Loaded 1 modules   (2108 inline 8-bit counters): 2108 [0x5, 0x6),
#185	INITED cov: 255 ft: 560 corp: 174/9437b exec/s: 0 rss: 33Mb
#2097152	pulse  cov: 259 ft: 575 corp: 185/12Kb lim: 4096 exec/s: 4045 rss: 423Mb
#2430540	DONE   cov: 259 ft: 575 corp: 185/12Kb lim: 4096 exec/s: 4044 rss: 423Mb
Done 2430540 runs in 601 second(s)
stat::number_of_executed_units: 2430540
stat::average_exec_per_sec:     4044
stat::new_units_added:          1847
stat::slowest_unit_time_sec:    0
stat::peak_rss_mb:              423
"""

TESTING = """\
## Bugs found

| # | Found by | Symptom | Minimised repro | Root cause | Fix |
| --- | --- | --- | --- | --- | --- |
| 1 | a | b | c | d | e |
| 2 | a | b | c | d | e |
| 3 | a | b | c | d | e |

Apart from that, nothing.

## Next section

| 9 | not a bug row |
"""


def passing() -> list[rc.Check]:
    return [
        rc.Check("Stress", True, 30.0, "lost updates; invariants", {"runs": 5}),
        rc.Check("Shutdown under load", True, 20.0, "exit 0 after 0.05 to 0.20 s"),
        rc.Check(
            "Difftest",
            True,
            60.0,
            "0 mismatches",
            {
                "commands": {"locked": 1_000_000, "sn": 1_000_000},
                "oracle": "Redis server v=8.12.2 sha=00000000:0 malloc=jemalloc-5.3.0 bits=64",
            },
        ),
        rc.Check(
            "Fuzz",
            True,
            601.0,
            "10 minutes",
            {"seconds": 600, "number_of_executed_units": 2_430_540},
        ),
    ]


class LoggedTest(unittest.TestCase):
    def test_creates_the_logs_folder(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "not" / "there" / "yet.log"
            code, output = rc.logged([sys.executable, "-c", "print('hello')"], log)
            self.assertEqual((code, output), (0, "hello\n"))
            self.assertEqual(log.read_text(), "hello\n")


class ParsingTest(unittest.TestCase):
    def test_reads_libfuzzers_final_stats_and_last_coverage_line(self) -> None:
        stats = rc.fuzz_stats(FUZZ_LOG)
        self.assertEqual(stats["number_of_executed_units"], 2_430_540)
        self.assertEqual(stats["average_exec_per_sec"], 4044)
        self.assertEqual(stats["new_units_added"], 1847)
        self.assertEqual(stats["peak_rss_mb"], 423)
        self.assertEqual((stats["cov"], stats["ft"], stats["corpus"]), (259, 575, 185))

    def test_a_run_that_stopped_early_has_no_stats(self) -> None:
        self.assertEqual(rc.fuzz_stats("==1==ERROR: AddressSanitizer: heap-buffer-overflow\n"), {})

    def test_counts_only_the_bugs_tables_rows(self) -> None:
        self.assertEqual(rc.bugs_found(TESTING), 3)
        self.assertEqual(rc.bugs_found("no such section"), 0)

    def test_the_difftests_pass_line(self) -> None:
        line = rc.PASS_LINE.search("  200/200 seeds\nPASS: 1,000,000 commands, 0 mismatches\n")
        self.assertIsNotNone(line)
        assert line is not None
        self.assertEqual(line.group(1), "1,000,000")


class DocsTest(unittest.TestCase):
    def test_testing_block_lists_every_check(self) -> None:
        text = rc.testing_block("20270101-000000-release-abc1234", "abc1234", passing())
        self.assertIn("every check passed", text)
        self.assertIn("| Difftest | passed | 0 mismatches |", text)
        self.assertEqual(text.count("| passed |"), 4)

    def test_testing_block_says_which_failed(self) -> None:
        checks = passing()
        checks[3] = rc.Check("Fuzz", False, 3.0, "exit code 77: SUMMARY: ...")
        text = rc.testing_block("r", "abc1234", checks)
        self.assertIn("1 failed", text)
        self.assertIn("| Fuzz | **failed** | exit code 77", text)

    def test_readme_block_gives_the_numbers(self) -> None:
        text = rc.readme_block("r", passing(), 3)
        self.assertIn("2,000,000 random commands sent to coreshard and to Redis 8.12.2", text)
        self.assertIn("1,000,000 in each mode on 4 threads", text)
        self.assertIn("fuzzed for 10 minutes (2,430,540 runs)", text)
        self.assertIn("Bugs found so far: 3", text)

    def test_readme_block_says_a_check_failed(self) -> None:
        checks = passing()
        checks[0] = rc.Check("Stress", False, 3.0, "1 of 5 runs failed")
        self.assertIn("failed: Stress.", rc.readme_block("r", checks, 3))

    def test_writes_only_its_block(self) -> None:
        doc = "a\n<!-- generated:release-checks -->\nold\n<!-- /generated:release-checks -->\nb\n"
        text, found = rc.replace_block(doc, "release-checks", "new\n")
        self.assertTrue(found)
        self.assertEqual(
            text,
            "a\n<!-- generated:release-checks -->\nnew\n<!-- /generated:release-checks -->\nb\n",
        )


if __name__ == "__main__":
    unittest.main()

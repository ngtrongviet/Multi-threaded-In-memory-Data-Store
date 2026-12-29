"""Unit tests for bench/profiling.py's readers: folded stacks and strace -c's table.

    python3 -m unittest discover -s tests/bench -v

Needs PyYAML (bench/requirements.txt), as bench/profiling.py imports bench/run_matrix.py.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))

import profiling  # noqa: E402

# strace 6.8's table (Ubuntu 24.04), from a sandbox run of coreshard sn, a few rows left out.
STRACE_TABLE = """\
% time     seconds  usecs/call     calls    errors syscall
------ ----------- ----------- --------- --------- ----------------
 41.38    1.535412          11    128681     64321 recvfrom
 31.65    1.174392          17     67204           sendto
 16.70    0.619853          16     37467           write
  7.00    0.259656          19     13247           epoll_wait
  3.13    0.116007          10     10933           read
  0.05    0.001799          56        32           close
  0.04    0.001570          41        38         6 accept4
------ ----------- ----------- --------- --------- ----------------
100.00    3.710652          14    257669     64327 total
"""

SEND = (
    "coreshard-serve;start_thread;coreshard::server::EventLoop::run_once(int);"
    "coreshard::server::Connection::flush();__libc_send;entry_SYSCALL_64_after_hwframe_[k];"
    "do_syscall_64_[k];__x64_sys_sendto_[k];__sys_sendto_[k];tcp_sendmsg_[k];"
    "net_rx_action_[k];tcp_v4_rcv_[k]"
)
WAKE = (
    "coreshard-serve;start_thread;coreshard::server::EventLoop::run_once(int);"
    "coreshard::msg::Outbox::flush();coreshard::msg::Mailbox::notify(unsigned long) const;"
    "__libc_write;entry_SYSCALL_64_after_hwframe_[k];do_syscall_64_[k];__x64_sys_write_[k];"
    "ksys_write_[k];vfs_write_[k];eventfd_write_[k]"
)
ALLOC = (
    "coreshard-serve;start_thread;coreshard::server::EventLoop::run_once(int);"
    "coreshard::server::ShardDispatcher::send_request(unsigned short, "
    "std::vector<std::__cxx11::basic_string<char, std::char_traits<char>, "
    "std::allocator<char> > >);operator new(unsigned long);malloc;_int_malloc"
)
PARSE = (
    "coreshard-serve;start_thread;coreshard::server::EventLoop::run_once(int);"
    "coreshard::server::Connection::execute_complete_commands();"
    "coreshard::resp::Parser::parse(std::span<char const, 18446744073709551615ul>, "
    "coreshard::resp::Command&, unsigned long&)"
)
INTERRUPT = "coreshard-serve;start_thread;asm_sysvec_apic_timer_interrupt_[k];hrtimer_interrupt_[k]"


class StraceTableTest(unittest.TestCase):
    def test_reads_every_call_and_the_total(self) -> None:
        table = profiling.parse_strace_summary(STRACE_TABLE)
        calls = {c["name"]: c for c in table["calls"]}
        self.assertEqual(len(calls), 7)
        self.assertEqual(calls["recvfrom"]["calls"], 128681)
        self.assertEqual(calls["recvfrom"]["errors"], 64321)
        self.assertEqual(calls["sendto"]["errors"], 0)  # a blank errors column
        self.assertEqual(calls["accept4"]["errors"], 6)
        self.assertAlmostEqual(calls["write"]["time_pct"], 16.70)
        self.assertEqual(table["total"]["calls"], 257669)
        self.assertEqual(sum(c["calls"] for c in table["calls"]), 257602)

    def test_a_table_without_its_total_row_adds_up_its_calls(self) -> None:
        text = "\n".join(line for line in STRACE_TABLE.splitlines() if "total" not in line)
        self.assertEqual(profiling.parse_strace_summary(text)["total"]["calls"], 257602)

    def test_no_table_is_an_error(self) -> None:
        with self.assertRaises(ValueError):
            profiling.parse_strace_summary("strace: attach: ptrace(PTRACE_SEIZE, 1): denied\n")


class FoldedStacksTest(unittest.TestCase):
    def area(self, stack: str) -> str:
        return profiling.area_of(stack.split(";")[1:])

    def test_a_sample_inside_a_system_call_counts_for_that_call(self) -> None:
        self.assertEqual(self.area(SEND), "syscall sendto")  # loopback delivery included
        self.assertEqual(self.area(WAKE), "syscall write (eventfd)")

    def test_user_space_counts_for_the_innermost_part_that_matches(self) -> None:
        self.assertEqual(self.area(ALLOC), "malloc / free")
        self.assertEqual(self.area(PARSE), "RESP parser")
        self.assertEqual(self.area(INTERRUPT), "kernel, outside system calls")

    def test_short_names_drop_arguments_and_template_parameters(self) -> None:
        self.assertEqual(
            profiling.short_name(PARSE.split(";")[-1]), "coreshard::resp::Parser::parse"
        )
        self.assertEqual(
            profiling.short_name("std::vector<std::string>::push_back(std::string&&)"),
            "std::vector::push_back",
        )
        self.assertEqual(profiling.short_name("tcp_sendmsg_[k]"), "tcp_sendmsg [kernel]")

    def test_short_names_keep_anonymous_namespaces_and_operators(self) -> None:
        self.assertEqual(
            profiling.short_name(
                "coreshard::cmd::(anonymous namespace)::get_command(coreshard::cmd::Args)"
            ),
            "coreshard::cmd::(anonymous namespace)::get_command",
        )
        self.assertEqual(
            profiling.short_name("std::operator<< <std::char_traits<char> >(std::ostream&, char)"),
            "std::operator<<",
        )
        self.assertEqual(
            profiling.short_name("std::_Function_handler<void ()>::operator()(int) const"),
            "std::_Function_handler::operator() const",
        )

    def test_summary_counts_samples_areas_and_callers_once_per_stack(self) -> None:
        recursive = (
            "coreshard-serve;coreshard::server::EventLoop::run_once(int);"
            "coreshard::server::EventLoop::run_once(int);coreshard::resp::Parser::parse()"
        )
        lines = [f"{SEND} 30", f"{WAKE} 10", f"{ALLOC} 5", f"{recursive} 5", "garbage", ""]
        summary = profiling.summarize_folded(lines)
        self.assertEqual(summary.cpu_ns, 50)
        self.assertEqual(summary.areas["syscall sendto"], 30)
        self.assertEqual(summary.areas["RESP parser"], 5)
        self.assertEqual(summary.inclusive["coreshard::server::EventLoop::run_once"], 50)
        self.assertEqual(summary.self_time["tcp_v4_rcv [kernel]"], 30)

    def test_report_shows_the_tables(self) -> None:
        summary = profiling.summarize_folded([f"{SEND} 3", f"{PARSE} 1"])
        table = profiling.parse_strace_summary(STRACE_TABLE)
        profile = {
            "run": "20270101-000000-profile-abcdef0",
            "point": "coreshard-sn.c4.B.uniform.memtier.p16.t8x32",
            "cores": 4,
            "throughput_rps": 790000.0,
            "server_cpu": {"a/1": 1.0, "a/2": 0.99, "a/3": 0.98, "a/4": 0.97, "a/5": 0.02},
            "perf_seconds": 30.0,
            "cpu_ns": summary.cpu_ns * 1_000_000_000,
            "areas": profiling.ranked(summary.areas, summary.cpu_ns, 10),
            "self": profiling.ranked(summary.self_time, summary.cpu_ns, 10),
            "inclusive": profiling.ranked(summary.inclusive, summary.cpu_ns, 10),
            "strace": {
                "requests": 1_000_000,
                "throughput_rps": 100_000.0,
                "total_calls": table["total"]["calls"],
                "per_request": table["total"]["calls"] / 1_000_000,
                "calls": [{**c, "per_request": c["calls"] / 1_000_000} for c in table["calls"]],
            },
            "problems": [],
        }
        # The counts are ns: here, 3 s and 1 s of CPU time.
        profile["areas"] = [[n, c * 1_000_000_000, p] for n, c, p in profile["areas"]]
        text = profiling.report(profile)
        self.assertIn("| syscall sendto | 3.0 | 75.0% |", text)
        self.assertIn("4.0 s of server CPU time in 30 s, 0.13 CPUs, or 0.17 µs per request", text)
        self.assertIn("790,000 requests/s", text)
        self.assertIn("100% / 99% / 98% / 97% busy", text)
        self.assertIn("0.258 system calls per request", text)
        self.assertIn("| `recvfrom` | 128,681 | 64,321 | 0.129 |", text)

    def test_reports_of_older_runs_read_their_samples_key(self) -> None:
        older = {"run": "r", "point": "p", "throughput_rps": 1e6, "samples": 2_000_000_000}
        self.assertIn("2.0 s of server CPU time in 2 s", profiling.report(older, perf_seconds=2))
        self.assertNotIn("CPU time", profiling.report(older))  # no window: no rate


if __name__ == "__main__":
    unittest.main()

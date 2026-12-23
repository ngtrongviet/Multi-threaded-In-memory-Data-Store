"""Tests of the differential-test harness itself (spec M2: "prove the harness works"): its RESP
client, comparison rules, generator, minimiser and repro files, then a whole difftest run of
coreshard against a second coreshard, which must find nothing. The planted-bug control, which
needs a build of its own, runs in CI (.github/workflows/difftest.yml)."""

from __future__ import annotations

import re

import difftest
import gen
import minimize
from resp_client import RespClient


def test_resp_client_returns_typed_replies(server):
    with RespClient(server.host, server.port) as client:
        assert client.call(b"PING") == ("+", b"PONG")
        assert client.call(b"SET", b"k", b"v\r\n\x00") == ("+", b"OK")
        assert client.call(b"GET", b"k") == ("$", b"v\r\n\x00")
        assert client.call(b"GET", b"missing") == ("$", None)
        assert client.call(b"INCR", b"n") == (":", 1)
        assert client.call(b"MGET", b"k", b"missing") == ("*", [("$", b"v\r\n\x00"), ("$", None)])
        kind, text = client.call(b"INCR", b"k")
        assert (kind, difftest.first_word(text)) == ("-", "ERR")
        client.send([[b"ECHO", b"a"], [b"ECHO", b""]])  # a pipeline: two commands, one write
        assert [client.read(), client.read()] == [("$", b"a"), ("$", b"")]


def test_comparison_normalises_errors_ttls_and_info_only():
    same = difftest.same
    assert same([b"GET", b"k"], ("$", b"v"), ("$", b"v"))
    assert not same([b"GET", b"k"], ("$", b"v"), ("$", b"w"))
    assert not same([b"GET", b"k"], ("$", None), ("$", b""))
    assert not same([b"DBSIZE"], (":", 1), ("$", b"1"))
    assert same([b"INCR", b"k"], ("-", "ERR value is not an integer"), ("-", "ERR other text"))
    assert not same([b"INCR", b"k"], ("-", "ERR x"), ("-", "WRONGTYPE x"))
    assert not same([b"INCR", b"k"], ("-", "ERR x"), (":", 1))
    assert same([b"TTL", b"k"], (":", 1000), (":", 999))
    assert not same([b"ttl", b"k"], (":", 1000), (":", 998))
    assert same([b"PTTL", b"k"], (":", 1_000_000), (":", 999_000))
    assert not same([b"pttl", b"k"], (":", 1_000_000), (":", 998_999))
    assert not same([b"TTL", b"k"], (":", -1), (":", 0))  # -1 and -2 aren't times
    assert not same([b"TTL", b"k"], (":", -2), (":", -1))
    assert same([b"INFO"], ("$", b"a"), ("$", b"b"))
    assert not same([b"GET", b"k"], ("$", b"v"), (difftest.CLOSED, "connection closed"))


def as_int64(arg: bytes) -> int | None:
    """arg's value if Redis's strict integer parser (string2ll) accepts it."""
    if re.fullmatch(rb"0|-?[1-9][0-9]*", arg) and -(2**63) <= int(arg) < 2**63:
        return int(arg)
    return None


def assert_cannot_expire_mid_run(amount: bytes, *, millis: bool) -> None:
    value = as_int64(amount)
    if value is not None and value > 0:
        assert value >= (1_000_000 if millis else 1000), amount


def test_generator_is_deterministic_and_keeps_its_rules():
    batches = list(gen.Generator(7).batches(20_000))
    assert batches == list(gen.Generator(7).batches(20_000))
    assert batches != list(gen.Generator(8).batches(20_000))
    assert all(1 <= len(batch) <= gen.MAX_BATCH for batch in batches)
    commands = [command for batch in batches for command in batch]
    assert len(commands) == 20_000
    known = [c for c in commands if c[0].upper() in gen.ARGC]
    assert 0.03 < sum(not gen.arity_ok(c) for c in known) / len(known) < 0.07  # about 5%
    for command in commands:
        name = command[0].upper()
        if name in (b"EXPIRE", b"PEXPIRE") and gen.arity_ok(command):
            assert_cannot_expire_mid_run(command[2], millis=name == b"PEXPIRE")
        if name == b"SET":  # options only from the spec: EX, PX, NX, XX
            i = 3
            while i < len(command):
                option = command[i].upper()
                assert option in (b"EX", b"PX", b"NX", b"XX"), command
                if option in (b"EX", b"PX") and i + 1 < len(command):
                    assert_cannot_expire_mid_run(command[i + 1], millis=option == b"PX")
                    i += 1
                i += 1
        if name == b"SELECT" and len(command) == 2:
            assert as_int64(command[1]) is None or not 1 <= as_int64(command[1]) <= 15


def test_multi_key_commands_name_up_to_100_keys():
    """Spec M4's scatter-gather test: MGET, DEL and EXISTS with 1-100 keys, checked by the
    difftest, so that in sn mode one command spans every shard."""
    commands = [c for batch in gen.Generator(3).batches(20_000) for c in batch]
    counts = [len(c) - 1 for c in commands if c[0].upper() in (b"MGET", b"DEL", b"EXISTS")]
    counts = [n for n in counts if n > 0]  # wrong-arity variants have none
    assert min(counts) == 1
    assert 50 < max(counts) <= 100
    assert 0.05 < sum(n > 6 for n in counts) / len(counts) < 0.15  # about one in ten


def test_concurrent_streams_have_disjoint_keys_and_no_whole_keyspace_commands():
    streams = [gen.Generator(5, prefix=b"c%d:" % i, whole_keyspace=False) for i in range(2)]
    assert all(key.startswith(b"c0:") for key in streams[0].keys)
    assert all(key.startswith(b"c1:") for key in streams[1].keys)
    names = {c[0].upper() for batch in streams[0].batches(5_000) for c in batch}
    assert names.isdisjoint(gen.WHOLE_KEYSPACE)


def test_minimiser_keeps_exactly_what_the_mismatch_needs():
    commands = [[b"C%d" % i] for i in range(200)]

    def reproduces(candidate):  # a bug that needs C17, then C150, before the last command
        names = [c[0] for c in candidate]
        return (
            names[-1] == b"C199"
            and b"C17" in names
            and b"C150" in names
            and names.index(b"C17") < names.index(b"C150")
        )

    assert minimize.minimize(commands, reproduces) == [[b"C17"], [b"C150"], [b"C199"]]
    assert minimize.minimize([[b"ONLY"]], lambda candidate: True) == [[b"ONLY"]]


def test_repro_files_round_trip(tmp_path):
    commands = [[b"SET", b"k\r\n", b"\x00v"], [b"MGET", b"k\r\n", b"x"]]
    expected = [("+", b"OK"), ("*", [("$", b"\x00v"), ("$", None)])]
    path = minimize.save_repro(
        tmp_path, commands, expected, ("*", None), mode="sequential", notes=[]
    )
    assert path.name == "0001.txt"
    repro = minimize.load_repro(path)
    assert (repro.commands, repro.expected, repro.mode) == (commands, expected, "sequential")
    second = minimize.save_repro(
        tmp_path, commands, expected, ("*", None), mode="pipeline", notes=[]
    )
    assert second.name == "0002.txt"


def test_difftest_finds_nothing_between_two_identical_servers(server):
    subject = difftest.Server("coreshard", server.port)
    oracle = difftest.start_coreshard(server.process.args[0])  # a second process, same binary
    try:
        for seed in (1, 2):
            assert difftest.run_seed(oracle, subject, seed, 1_000) is None
        assert difftest.run_concurrent(oracle, subject, 3, 4, 500) is None
        commands = [command for batch in gen.Generator(4).batches(300) for command in batch]
        assert difftest.first_mismatch(oracle, subject, commands, "pipeline") is None
    finally:
        oracle.stop()

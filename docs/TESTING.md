# coreshard: testing

Real Redis is the oracle. The differential test sends the same random command streams to Redis
and to coreshard and compares every reply; it is the project's most valuable test. Sanitizers
guard memory and undefined behaviour (and, from M3, threads), and FakeClock unit tests make expiry
deterministic. Every layer runs in CI from the milestone that introduced it.

## Layers

| Layer | Tool | What it proves | When it runs |
| --- | --- | --- | --- |
| Unit | GoogleTest | Buffer, RESP parser and writer, store, every command, connection, event loop | Every build; CI on every preset |
| Integration | pytest + redis-py against a real server process | Real sockets, pipelining, a 10 MB value, 500 connections, client compatibility; every difftest repro as a regression case | CI: release and asan |
| Differential | `tests/diff` against Redis 8.12.2 | The same replies as Redis for random streams, on one connection and on 16 | CI: 20 seeds × 5,000 commands per push; locally 1M commands per milestone |
| Fuzz | libFuzzer + ASan | The RESP parser never crashes or misreads arbitrary bytes | CI: 60 s; locally 10 minutes per milestone |
| Memory and UB | ASan + UBSan (+ LSan) | No leaks, use-after-free or undefined behaviour in any test | CI: asan job, with planted canaries |
| Races | TSan | No data races | CI: tsan job, with a planted canary |

```bash
cmake --workflow --preset asan                                  # unit tests (also debug, release, tsan)
.venv/bin/pytest tests/integration                              # integration tests and repro regressions
python3 tests/diff/difftest.py --seeds 0-199 --commands 5000    # 1M commands, one connection
python3 tests/diff/difftest.py --concurrent 16 --commands 50000 # 16 connections x 50,000 commands
./build/fuzz/fuzz/resp_parser_fuzz /tmp/fuzz-new fuzz/corpus -max_total_time=600
```

## The differential test

- **Generator** (`tests/diff/gen.py`): seeded and reproducible. A weighted mix of the spec's
  commands over 50 keys per stream (three of them binary); values at the int64 limits, strings
  that only look like integers (`+5`, `007`, `" 1"`, `1e3`, empty), words, binary with CR, LF and
  NUL, and 1–4 KiB strings; about 5% of commands with a wrong number of arguments; pipelines of
  1–64 commands.
- **Deterministic replies only:** every TTL that is set is at least 1000 s, so nothing expires
  during a run (expiry timing is the FakeClock unit tests' job). Options outside the spec (SET
  GET/KEEPTTL, EXPIRE NX/XX/GT/LT, FLUSHALL ASYNC) and SELECT 1–15 are never sent.
- **Comparison** (`tests/diff/difftest.py`): replies must be equal, except that errors compare by
  their first word, TTL may differ by 1 s and PTTL by 1000 ms, and INFO is never compared.
- **Concurrent mode:** 16 connections with disjoint key prefixes, batches interleaved at random,
  several connections in flight at once. DBSIZE and FLUSHALL are left out, so each connection's
  replies don't depend on the interleaving.
- **On a mismatch** the stream is minimised (`tests/diff/minimize.py`: the whole prefix, halves,
  quarters, … single commands, each removal kept while the mismatch still reproduces on a fresh
  keyspace) and saved to `tests/diff/repros/NNNN.txt`. `tests/integration/test_diff_repros.py`
  replays every saved repro against coreshard from then on.
- **Positive control:** a build with `-DCORESHARD_PLANTED_BUG=ON` has a deliberate bug (INCR adds
  2; its `--version` line says so). The difftest must catch it and minimise it to at most three
  commands; CI checks this on every push.

## Bugs found

Every bug the difftest, the fuzzer or a sanitizer finds is logged here: the symptom, the
minimised repro, the root cause and the fix, with a regression test written before the fix.

| # | Found by | Symptom | Minimised repro | Root cause | Fix |
| --- | --- | --- | --- | --- | --- |

None yet. The parser fuzzer (M1: 2.43M runs) and the sanitizers have found nothing so far.

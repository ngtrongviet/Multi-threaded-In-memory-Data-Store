# coreshard: testing

Real Redis is the oracle. The differential test sends the same random command streams to Redis
and to coreshard and compares every reply; it is the project's most valuable test. Sanitizers
guard memory and undefined behaviour (and, from M3, threads), and FakeClock unit tests make expiry
deterministic. Every layer runs in CI from the milestone that introduced it.

## Layers

| Layer | Tool | What it proves | When it runs |
| --- | --- | --- | --- |
| Unit | GoogleTest | Buffer, RESP parser and writer, store, every command, connection, event loop; the striped store and the server under real threads | Every build; CI on every preset |
| Integration | pytest + redis-py against a real server process | Real sockets, pipelining, a 10 MB value, 500 connections, client compatibility; every difftest repro as a regression case | CI: release and asan, each with 1 thread and with 4 |
| Differential | `tests/diff` against Redis 8.12.2 | The same replies as Redis for random streams, on one connection and on 16 | CI: 20 seeds × 5,000 commands per push, then again on 4 threads; locally 1M commands per milestone |
| Fuzz | libFuzzer + ASan | The RESP parser never crashes or misreads arbitrary bytes | CI: 60 s; locally 10 minutes per milestone |
| Memory and UB | ASan + UBSan (+ LSan) | No leaks, use-after-free or undefined behaviour in any test | CI: asan job, with planted canaries |
| Races | TSan | No data races | CI: tsan job, with a planted canary |
| Stress | `tests/stress/counters.py`: 64 connections, 1M operations, locked mode on 4 threads | No lost update, no torn MSET, no error reply; under TSan, no race | CI: release and tsan |

```bash
cmake --workflow --preset asan                                  # unit tests (also debug, release, tsan)
.venv/bin/pytest tests/integration                              # integration tests and repro regressions
python3 tests/diff/difftest.py --seeds 0-199 --commands 5000    # 1M commands, one connection
python3 tests/diff/difftest.py --concurrent 16 --commands 50000 # 16 connections x 50,000 commands
CORESHARD_SERVER_ARGS="--mode=locked --threads 4" .venv/bin/pytest tests/integration
python3 tests/diff/difftest.py --seeds 0-199 --commands 5000 --threads 4
python3 tests/stress/counters.py                                # 64 connections, 1M operations
python3 tests/stress/counters.py --server build/tsan/coreshard-server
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

## Threads (M3)

Every suite runs again against coreshard in locked mode on 4 threads.

- **Unit:** `StripedStoreThreads` calls `cmd::execute` from several threads at once. INCRs on
  shared counters must all count, an MGET must never see part of an MSET, and two MSETs that name
  the same keys in opposite orders must not deadlock, with DEL, MGET, DBSIZE and FLUSHALL running
  alongside. `ServerTest` starts real servers: four threads behind one port, SIGINT and SIGTERM,
  a taken port, CPU pinning. ctest gives every test 120 s, so a deadlock fails one test instead of
  hanging the CI job.
- **Integration:** `CORESHARD_SERVER_ARGS="--mode=locked --threads 4"` adds those arguments to
  every server the tests start.
- **Differential:** `--mode locked --threads 4`, over one connection and over 16.
- **Stress** (`tests/stress/counters.py`): 64 connections, shared among worker processes so that
  Python's interpreter lock doesn't serialise them, run 1M operations in pipelines of 1–32. 40% are
  INCRs on 100 shared counters; the rest are GET, SET, MGET, MSET, DEL, EXISTS, APPEND and DBSIZE,
  so single-key, multi-key and whole-keyspace locks all contend. Afterwards the counters must sum
  to the INCRs that succeeded, no reply may be an error or of the wrong type, each connection's
  INCR replies for one counter must only go up, no MGET may see part of an MSET, and the server
  must exit 0 on SIGTERM without a sanitizer report.

**These tests fail when the locking is wrong.** With the stripe locks removed,
`ConcurrentIncrsLoseNothing` and `MsetIsAtomicToMget` fail, the stress test reports lost INCRs
and torn MGETs, and TSan reports data races. With the sort removed, `OpposingKeyOrdersDontDeadlock`
hangs until its timeout and TSan reports a lock-order inversion. On a machine with few cores a
race can lose only a handful of updates in a million operations; TSan reports it whatever the
timing, which is why the stress test also runs under the tsan preset.

**TSan and many locks.** TSan's deadlock detector follows at most 64 mutexes held by one thread.
DBSIZE and FLUSHALL hold all 64·N stripes, so with 2 or more threads TSan stops the server with
`CHECK failed: sanitizer_deadlock_detector.h`. `counters.py` therefore starts the server with
`detect_deadlocks=0` added to `TSAN_OPTIONS`, which leaves race detection on; do the same for any
other TSan run of a multi-threaded server that receives DBSIZE or FLUSHALL. The unit tests use 64
stripes, so they keep the detector, and with it the lock-order check.

## Bugs found

Every bug the difftest, the fuzzer or a sanitizer finds is logged here: the symptom, the
minimised repro, the root cause and the fix, with a regression test written before the fix.

| # | Found by | Symptom | Minimised repro | Root cause | Fix |
| --- | --- | --- | --- | --- | --- |

None yet. The parser fuzzer (M1: 2.43M runs) and the sanitizers have found nothing so far.

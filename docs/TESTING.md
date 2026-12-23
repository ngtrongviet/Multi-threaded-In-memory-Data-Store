# coreshard: testing

Real Redis is the oracle. The differential test sends the same random command streams to Redis
and to coreshard and compares every reply; it is the project's most valuable test. Sanitizers
guard memory and undefined behaviour (and, from M3, threads), and FakeClock unit tests make expiry
deterministic. Every layer runs in CI from the milestone that introduced it.

## Layers

| Layer | Tool | What it proves | When it runs |
| --- | --- | --- | --- |
| Unit | GoogleTest | Buffer, RESP parser and writer, store, every command, connection, event loop; the striped store and the server under real threads; sn mode's rings, routing and reply slots, and its servers byte for byte against locked mode | Every build; CI on every preset |
| Integration | pytest + redis-py against a real server process | Real sockets, pipelining, a 10 MB value, 500 connections, client compatibility; every difftest repro as a regression case | CI: release and asan, in both modes with 1, 2 and 4 threads |
| Differential | `tests/diff` against Redis 8.12.2 | The same replies as Redis for random streams, on one connection and on 16 | CI: 20 seeds × 5,000 commands and 16 × 5,000 at once, in both modes with 1, 2 and 4 threads; locally 1M commands per milestone |
| Fuzz | libFuzzer + ASan | The RESP parser never crashes or misreads arbitrary bytes | CI: 60 s; locally 10 minutes per milestone |
| Memory and UB | ASan + UBSan (+ LSan) | No leaks, use-after-free or undefined behaviour in any test | CI: asan job, with planted canaries |
| Races | TSan | No data races | CI: tsan job, with a planted canary |
| Stress | `tests/stress`: lost updates (64 connections, 1M operations) in both modes; sn mode's invariants; both again with rings of 8 | No lost update or error reply; no torn MSET in locked mode; replies in order; read-your-writes; no leak after a disconnect storm; no hang with tiny rings; under TSan, no race | CI: release, asan and tsan |

```bash
cmake --workflow --preset asan                                  # unit tests (also debug, release, tsan)
.venv/bin/pytest tests/integration                              # integration tests and repro regressions
python3 tests/diff/difftest.py --seeds 0-199 --commands 5000    # 1M commands, one connection
python3 tests/diff/difftest.py --concurrent 16 --commands 50000 # 16 connections x 50,000 commands
CORESHARD_SERVER_ARGS="--mode=locked --threads 4" .venv/bin/pytest tests/integration
python3 tests/diff/difftest.py --seeds 0-199 --commands 5000 --threads 4
python3 tests/stress/counters.py                                # 64 connections, 1M operations
python3 tests/stress/counters.py --server build/tsan/coreshard-server
python3 tests/diff/difftest.py --concurrent 16 --commands 62500 --mode sn --threads 4  # 1M at once
CORESHARD_SERVER_ARGS="--mode=sn --threads 4" .venv/bin/pytest tests/integration
python3 tests/stress/counters.py --mode sn                      # lost updates on 4 shards
python3 tests/stress/invariants.py                              # order, read-your-writes, storm
python3 tests/stress/invariants.py --queue-capacity 8           # back-pressure: rings of 8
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

## Shards (M4)

Every suite above runs in both modes with 1, 2 and 4 threads (spec M4's definition of done).
sn mode's five invariants (DESIGN.md) each have tests of their own:

| Invariant | Tests |
| --- | --- |
| 1. No shared data | Debug builds, and so the asan and tsan presets, assert on every store access that the thread owns the shard and the shard owns the key (`ShardKeyspaceDeathTest`); TSan watches every suite |
| 2. Read-your-writes | `Outbox.KeepsOrderThroughAFullRing`; `invariants.py` read-your-writes: 1M SET-then-GET pairs on 16 connections; at 4 shards another shard owns the key in about 3 pairs of 4 (a client can't tell which shard holds its connection, so it can't pick only remote keys) |
| 3. Reply order | `ReplySlotsTest`, which completes slots out of order; `SnServerTest.TenThousandPipelinedCommandsReplyInOrder`; `invariants.py` ordering |
| 4. Closed connections | `SnServer.ClientsThatLeaveMidStreamDontDisturbTheOthers`; `invariants.py` disconnect storm: 600 clients leave mid-stream, half with a reset, under ASan (no leak) and TSan (no race) |
| 5. No blocking | `Outbox` tests; `EventLoopTest.StopsReadingWhileTheDispatcherIsBacklogged`; `SnServerBackPressure` (rings of 2, pause after 4 waiting); the stress tests with `--queue-capacity 8` |

- **Byte for byte against locked mode:** `SnServerTest` runs the same command streams (single
  keys, multi-key commands split across shards, DBSIZE, FLUSHALL, errors) on 1, 2 and 4 shards
  and on locked mode's single thread, and compares every byte, also with eight connections at
  once. On a mismatch it names the first differing byte: `EXPECT_EQ` on megabytes of replies
  would print both in full and diff them line by line, which once took gigabytes and got the
  test killed.
- **The ring:** 100M sequence numbers from one thread to another in optimised builds, 1M under
  the sanitizers, in strict order with none lost.
- **Scatter-gather against Redis:** the difftest's MGET, DEL and EXISTS name 1 to 100 keys, so
  in sn mode they span every shard.
- **MSET in sn mode:** `counters.py` reports, without failing, how many MGETs saw part of an
  MSET: in sn mode a split MSET isn't atomic (DESIGN.md), and a large share do.
- **These tests fail when the code is wrong:** relaxing the ring's release/acquire pair makes TSan
  report a data race; sending multi-key commands whole to their first key's shard makes
  `SnServerTest` mismatch; leaking each dropped Response makes LeakSanitizer fail the disconnect
  storm; removing the output cap on delivered replies fails
  `ReplySlotsTest.TheOutputCapAppliesToRepliesFromOtherShards`.

## Bugs found

Every bug the difftest, the fuzzer or a sanitizer finds is logged here: the symptom, the
minimised repro, the root cause and the fix, with a regression test written before the fix.

| # | Found by | Symptom | Minimised repro | Root cause | Fix |
| --- | --- | --- | --- | --- | --- |
| 1 | Integration suite in sn mode (M4) | `test_client_that_never_reads_is_closed_at_the_output_cap` timed out now and then: a client that read nothing kept its connection with 120 MiB of replies queued | 12 pipelined `GET big` (a 10 MiB value) on a connection whose shard doesn't own `big` | Replies from other shards join the output when their slot completes, which skipped the 64 MiB check M1 makes before each command's reply | The check also runs where slots release into the output; regression test `ReplySlotsTest.TheOutputCapAppliesToRepliesFromOtherShards` |

Apart from that, the parser fuzzer (M1: 2.43M runs) and the sanitizers have found nothing so far.

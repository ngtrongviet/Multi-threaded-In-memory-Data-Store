# coreshard: testing

Real Redis is the oracle. The differential test sends the same random command streams to Redis
and to coreshard and compares every reply; it is the project's most valuable test. Sanitizers
guard memory and undefined behaviour (and, from M3, threads), and FakeClock unit tests make expiry
deterministic. Every layer runs in CI from the milestone that introduced it.

## Layers

| Layer | Tool | What it proves | When it runs |
| --- | --- | --- | --- |
| Unit | GoogleTest | Buffer, RESP parser and writer, store, every command, connection, event loop; the striped store and the server under real threads; sn mode's rings, routing and reply slots, and its servers byte for byte against locked mode; Dict against a model over 5M operations, and expiry with a FakeClock; the load generator's statistics, reply scanner and engine | Every build; CI on every preset |
| Integration | pytest + redis-py against a real server process | Real sockets, pipelining, a 10 MB value, 500 connections, client compatibility, keys expiring unread; every difftest repro as a regression case; the load generator against the server | CI: release and asan, in both modes with 1, 2 and 4 threads |
| Differential | `tests/diff` against Redis 8.12.2 | The same replies as Redis for random streams, on one connection and on 16 | CI: 20 seeds × 5,000 commands and 16 × 5,000 at once, in both modes with 1, 2 and 4 threads; locally 1M commands per milestone |
| Fuzz | libFuzzer + ASan | The RESP parser never crashes or misreads arbitrary bytes | CI: 60 s; locally 10 minutes per milestone |
| Memory and UB | ASan + UBSan (+ LSan) | No leaks, use-after-free or undefined behaviour in any test | CI: asan job, with planted canaries |
| Races | TSan | No data races | CI: tsan job, with a planted canary |
| Stress | `tests/stress`: lost updates (64 connections, 1M operations) in both modes; sn mode's invariants; both again with rings of 8 | No lost update or error reply; no torn MSET in locked mode; replies in order; read-your-writes; no leak after a disconnect storm; no hang with tiny rings; under TSan, no race | CI: release, asan and tsan |
| Benchmark smoke | `bench/micro/dict_bench` (Google Benchmark); `bench/run_matrix.py --profile smoke`, then `bench/plot.py`; `tests/bench` (unittest) | The micro-benchmarks build, pass clang-tidy and run, for all three tables; the benchmark pipeline runs end to end from a clean checkout; `bench/profiling.py` reads folded stacks and strace's table right, and `bench/optimisations.py` applies the keep rule right | CI: release, at 1,000 keys; the smoke profile with coreshard-loadgen standing in for memtier |
| Performance regression | `make bench-quick` against `bench/quick_baseline.json` | No silent slowdown over 10% (spec §7) | Locally, before merging a performance change |
| Release checks | `make release-check` (`tests/release/release_check.py`): stress, SIGTERM under load, the 1M-command difftest in both modes, 10 minutes of fuzzing | Spec §7's list before a release, in one command with one record | Locally, before a release (below); `tests/release` checks its parsing in CI |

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
build/release/bench/micro/dict_bench                            # Dict vs std and absl tables
python3 bench/memory_per_key.py                                 # 10M keys: coreshard vs Redis
./build/fuzz/fuzz/resp_parser_fuzz /tmp/fuzz-new fuzz/corpus -max_total_time=600
make release-check                                              # all of spec §7's, ~20 minutes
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
stripes, so they keep the detector, and with it the lock-order check: a server test that sends
DBSIZE to 4 threads sets `stripes_per_thread = 16` (M5's `KeysExpireWithoutBeingRead` hung under
TSan until it did).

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

## Dict and expiry (M5)

The spec's M5 tests, and where they are:

| Spec test | Test |
| --- | --- |
| 5M random operations (insert, find, erase, TTL update) on Dict and on a std::unordered_map model, compared after every operation, with a rehash under way for at least 20% of them | `DictModel.MatchesAnUnorderedMapOverMillionsOfRandomOperations`: each result and the size after every operation, 1,000 random keys every 100,000, every key at the end. 41.6% of the operations ran mid-rehash (`operations_mid_rehash` in `--gtest_output=xml`). Under TSan it runs 1M, since TSan adds nothing to a single thread |
| Erase the bucket being migrated | `Dict.ErasingTheBucketBeingMovedKeepsEveryOtherKey`: one key while its bucket is still in the old array, the rest after it moved |
| Update a key still in ht[0] during a rehash | `Dict.UpdatingAKeyStillInTheOldArrayChangesItInPlace`: the same entry, no second copy, before and after the move |
| clear() mid-rehash | `Dict.ClearInTheMiddleOfARehashLeavesAnEmptyWorkingTable` (ASan checks the freeing) |
| Empty and 64 MiB keys and values | `Dict.EmptyAndSixtyFourMebibyteKeysAndValues` |
| 100,000 keys with random TTLs, a FakeClock advanced in steps: no expired key visible, every live key visible | `Expiry.EveryKeyIsVisibleExactlyUntilItExpires` (lazy expiry) and `Expiry.ActiveExpiryDeletesExpiredKeysThatNothingReads` (active expiry alone, checked by the key count) |
| Under constant TTL churn, the heap stays bounded | `Expiry.TheHeapStaysBoundedUnderTtlChurn`: 1M changes to 1,000 keys, the heap never above twice the keys with a TTL |
| Re-run the full difftest in both modes | Every milestone's local 1M-command runs, and CI's matrix |

- **Active expiry through a server:** `ServerModeTest.KeysExpireWithoutBeingRead` (both modes,
  4 threads; nothing is sent while the keys expire, so each loop must wake for its own
  deadlines), the integration test `test_keys_expire_without_being_read` (every mode and thread
  count in CI), and `StripedStoreTimers` for locked mode's shares of the stripes.
- **These tests fail when the code is wrong:** lookups that skip the old array mid-rehash fail
  the model test and two edge cases; a TTL version counter per entry instead of per Dict fails
  `Expiry.ARecreatedKeyIgnoresTheDeadlineOfTheOldOne`; no heap rebuild fails the churn test;
  popping items without checking their version fails
  `Expiry.AnExtendedTtlOutlivesTheOldDeadline`; a loop that starts asleep fails
  `KeysExpireWithoutBeingRead` in locked mode.
- **Numbers:** `dict_bench` (insert and find throughput at 1K, 1M and 10M keys; latency per
  insert while growing to 10M) and `bench/memory_per_key.py` (RSS per key at 10M keys against
  Redis's `used_memory`). Their output goes into `results/notes.md`.

## Load generator (M6)

The spec's M6 tests, and where they are:

| Spec test | Test |
| --- | --- |
| Zipf: the rank-1 frequency over 10M draws within 1% of theory | `LoadgenZipf.RankOneFrequencyOverTenMillionDrawsMatchesTheory`: θ 0.9 and 0.99 over 1M keys, ranks 1 and 2 (YCSB's method makes both exact; it approximates from rank 3 on) |
| Poisson: the mean and coefficient of variation of the inter-arrival times each within 1% of theory | `LoadgenPoisson.GapsHaveThePoissonMeanAndCoefficientOfVariation`: 10M gaps at 250,000 per second; mean 4 µs, coefficient of variation 1 |
| HdrHistogram: merging per-thread histograms gives the same result as recording everything into one | `LoadgenHistogram.MergedPerThreadHistogramsEqualOneHistogram`: 1M values from 1 ns to 1 s over 8 histograms; count, min, max, mean, standard deviation, seven percentiles and every bucket |

- **The rest of the tool:** `LoadgenReply` scans every RESP2 reply type, cut at every byte;
  `LoadgenWorkload` checks the request bytes, the key range and the mix's shares;
  `LoadgenEngineTest` runs the engine against an in-process server in both modes (preload, open
  and closed loop, MGET with Zipf keys) and checks how its two clocks relate: timed from the
  send, no percentile is above the same one timed from the intended send, and in closed loop the
  two are equal. `LoadgenEngine` checks the validity rules: errors, unfinished requests, send-lag
  p99 over 1 ms, a thread over 90% CPU. `tests/integration/test_loadgen.py` drives the binary
  against a real server in every mode and thread count in CI.
- **Under TSan:** `LoadgenEngineTest`'s server has 2 × 16 stripes, because its preload test sends
  DBSIZE, which holds every stripe; with the default 64 per thread it hung under TSan, as
  `KeysExpireWithoutBeingRead` did in M5 ("TSan and many locks", above).
- **Coordinated omission, corrected:** `test_a_server_stall_shows_up_in_open_loop_latency`
  freezes the server (SIGSTOP) for 300 ms of a 2 s run at 2,000 requests/s. About 600 requests
  fall due during the stall, so the p99 must exceed 100 ms and the maximum 250 ms; in the sandbox
  they came out at 279 ms and 300 ms, with the send-lag p99 at 179 µs. Timed from each send
  instead, as a closed-loop client like memtier times, the same run shows the stall only in its
  maximum: just the one request per connection sent before the server came back waited it out,
  and the test requires that p99 to stay under a tenth of the other. In the sandbox it was 205 µs.
- **Validity in a real run:** `bench/run_matrix.py` repeats a repetition that fails a check up to
  three times and leaves out one that still fails, counting it in the figure's note; at low load,
  the `validate` group must show coreshard-loadgen's p50, timed from the send as memtier's is,
  within about 10% of memtier's (`docs/BENCHMARKS.md`, "The load generator").
- **Running them:**

```bash
ctest --preset release -R Loadgen                              # the unit tests above
pytest tests/integration/test_loadgen.py -q                    # against build/release's server
python3 bench/run_matrix.py --profile smoke --out /tmp/runs    # the pipeline, as in CI
make bench-quick                                               # 2 minutes; needs memtier
make bench-validate                                            # 15 minutes; needs memtier
```

## Before a release

`make release-check` (about 20 minutes) runs spec §7's checks in one go: on the release build,
and on the asan and fuzz builds, which it builds first. Each check's command and output go to
`results/checks/<run-id>/`, with a `summary.json` of the results and versions, and the table
below and the README's testing summary are written from them. A failed check fails the command.

| Check | What runs | Passes when |
| --- | --- | --- |
| Stress | CI's five stress runs: lost updates in both modes, sn's invariants, and both again with rings of 8 messages | each run ends with `PASS` |
| Shutdown under load | SIGTERM while 16 connections pipeline SETs and GETs, in both modes on 4 threads, with the release and the asan build | exit code 0 within 10 s, the shutdown line printed, no sanitizer report (under asan, LeakSanitizer checks the exit) |
| Difftest | 1,000,000 commands in each mode (seeds 0–199, 5,000 each, one connection) against Redis, on 4 threads | 0 mismatches; a mismatch's minimised repro goes to `tests/diff/repros/` |
| Fuzz | the RESP parser for 10 minutes from the committed corpus; new inputs go to `build/release-check/`, so the corpus doesn't change | no crash, leak or failed property, and no input slower than 10 s |

`python3 tests/release/release_check.py --quick` rehearses every check at a small size in about 2
minutes, writing only to `build/release-check/`; `--only` runs some of the checks.

<!-- generated:release-checks -->
Run `20261229-012853-release-2167894` (`make release-check` on commit `2167894`): every check passed.

| Check | Result | What ran |
| --- | --- | --- |
| Stress | passed | lost updates (64 connections, 1M operations) in both modes; sn's invariants; both again with rings of 8 messages |
| Shutdown under load | passed | SIGTERM during load from 16 connections, locked and sn on 4 threads, release and asan builds: exit 0 within 2 to 164 ms, no sanitizer report |
| Difftest | passed | 1,000,000 commands in locked mode and 1,000,000 in sn mode (4 threads each) against Redis 8.12.2, over one connection: 0 mismatches |
| Fuzz | passed | 10 minutes: 2,493,643 runs (4,149/s), 647 new inputs, peak RSS 505 MB: no crash, leak or timeout |
<!-- /generated:release-checks -->

## Bugs found

Every bug the difftest, the fuzzer or a sanitizer finds is logged here: the symptom, the
minimised repro, the root cause and the fix, with a regression test written before the fix.

| # | Found by | Symptom | Minimised repro | Root cause | Fix |
| --- | --- | --- | --- | --- | --- |
| 1 | Integration suite in sn mode (M4) | `test_client_that_never_reads_is_closed_at_the_output_cap` timed out now and then: a client that read nothing kept its connection with 120 MiB of replies queued | 12 pipelined `GET big` (a 10 MiB value) on a connection whose shard doesn't own `big` | Replies from other shards join the output when their slot completes, which skipped the 64 MiB check M1 makes before each command's reply | The check also runs where slots release into the output; regression test `ReplySlotsTest.TheOutputCapAppliesToRepliesFromOtherShards` |
| 2 | Unit test `ServerModeTest.KeysExpireWithoutBeingRead`, locked mode (M5) | 400 ms after 200 keys got a 50 ms TTL, DBSIZE still counted 150 of them | The test itself: 200 `SET short:<i> v PX 50` on 4 threads, wait, `DBSIZE` | A loop slept in `epoll_wait` until its first event and only then ran its timers, so a thread no client had connected to never expired the keys in its share of the stripes | The first iteration runs the timers, which then say how long to sleep; the test is the regression test |
| 3 | The `validate` table of the first full benchmark run (M6) | coreshard-loadgen's p50 came out 24.2% above memtier's at 1,000 requests/s, where the spec allows about 10% | The `validate` group of `bench/matrix.yaml`: sn on 4 cores, 1,000 requests/s over 4 connections | The two tools started the clock at different moments: coreshard-loadgen at each request's intended send time (as F2 must), memtier at its actual send. At this load each send waits for a sleeping thread to wake (send-lag p50 33 µs on the reference machine), which only the first clock counts. memtier could also run on any of the 8 client CPUs, coreshard-loadgen on one | coreshard-loadgen also times every request from its send, the check compares that with memtier, and memtier gets coreshard-loadgen's CPU (`make bench-validate` runs the check alone); regression tests: the two-clock checks in `LoadgenEngineTest` and `test_loadgen.py` |

Apart from that, the parser fuzzer (M1: 2.43M runs) and the sanitizers have found nothing so far.
One sanitizer report was a false alarm, in a test (M5): Clang's asan build failed
`EventLoopTest.PausesAcceptingWhileOutOfFileDescriptors` with "object has invalid vptr" in
`LockedDispatcher::run_timers`. UBSan's vptr check needs a pipe the first time it verifies a type,
and under Clang M5's timers were the first code to verify `LockedDispatcher` (GCC does it while the
fixture constructs the dispatcher; Clang doesn't check constructors), inside the test's file
limit, where no pipe can open. The test now runs a client through the loop before it lowers the
limit (see its comment).

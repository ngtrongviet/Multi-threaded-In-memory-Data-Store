# Benchmarks

How fast coreshard is, against which baselines, measured how. The numbers answer the six
questions of spec §8: how throughput scales with cores in `sn` and `locked` mode and against
Redis; what p50, p99 and p99.9 are at a given offered load; how key skew affects each design;
what a cross-shard hop costs; whether incremental rehashing keeps inserts flat while the table
grows; and how much memory a key takes next to Redis.

Every figure and table in the Results section comes from one run of `make bench-all`, whose raw
output is committed under `results/raw/<run-id>/`. The blocks between `<!-- generated:... -->`
markers are written by `bench/plot.py`; never edit them by hand. If a number is wrong, fix the
script or the run and regenerate.

## Reproduce

| Command | What it does | Time |
| --- | --- | --- |
| `make bench-quick` | coreshard `sn` on 4 cores, three 5 s runs of each point: memtier at depths 16 and 1, then one open-loop point; compares the median closed-loop throughputs with `bench/quick_baseline.json` and exits 2 if one fell by more than 10% | 2 min |
| `make bench-cv` | memtier, workload B, uniform keys, 5 runs each: coreshard in both modes on 1, 2 and 4 cores, Redis with `io-threads` 1 and 4 (spec M6 task 1) | 50 min |
| `make bench-all` | the whole matrix in `bench/matrix.yaml`, then every figure and table | 5.5 h |
| `make figures` | the figures and tables again, from the newest full run | 10 s |

Each needs a release build (`make build` runs first), `memtier_benchmark` and `redis-server` from
the Redis APT repository (spec §9 step 3; the versions are in `results/ENVIRONMENT.md`), and the
packages in `bench/requirements.txt`. An interrupted run continues with
`python3 bench/run_matrix.py --resume results/raw/<run-id>`; `--dry-run` prints a profile's
points and its duration without running anything.

## Hardware

One laptop: an Intel Core Ultra 5 225H (4 performance, 8 efficiency and 2 low-power efficiency
cores, no SMT), running everything inside WSL2 (Ubuntu 24.04, 14 vCPUs). The
full record is `results/ENVIRONMENT.md`; each run also copies it and stores the tool versions,
`lscpu`, the kernel and the git SHA in its `run.json`.

- **CPU split** (spec §8 Method 1): servers run on vCPUs 2 (1 core), 2–3 (2 cores) or 2–5
  (4 cores), the load generators on vCPUs 6–13; vCPUs 0 and 1 stay free for everything else
  (the harness, WSL2's own processes, the kernel's housekeeping threads). Loopback packets are
  processed on the CPU that sends them, so that work stays on the server's and the client's own
  vCPUs. With no SMT, no two vCPUs are hyperthread siblings.
- **What can't be pinned:** WSL2's vCPUs are threads of a Hyper-V virtual machine, and Windows
  decides which physical core runs each one, performance or efficiency. `taskset` pins a vCPU,
  not a kind of core, which is the main source of run-to-run spread here.
- **Quiet machine** (spec §8 Method 2): on mains power, Windows set to its best-performance power mode,
  browsers closed, Windows Update paused, a fixed `processors` and `memory` in `.wslconfig`.

## Systems

| System | Configuration | Why it is a fair comparison |
| --- | --- | --- |
| coreshard `sn` | `--mode=sn --threads N --cpus <N vCPUs>` | The design under test: a shard per core, messages between shards |
| coreshard `locked` | `--mode=locked --threads N --cpus <N vCPUs>` | The same code with one striped, locked table instead: the ablation |
| Redis, `io-threads` 1 | `bench/redis/redis.conf`, no persistence, pinned to 1 vCPU | The classic single-threaded design |
| Redis, `io-threads` N | the same file with `--io-threads N`, pinned to N vCPUs | Redis's own multi-core answer: threaded I/O around one data thread |
| N × Redis | N instances with `io-threads 1`, one per vCPU, each holding 1/N of the keys | Sharding in the client: no cross-core hop at all, but clients must know the topology |

Valkey and Dragonfly were cut (spec §12 cut 4), as were Zipf θ = 1.2 (cut 5) and the 1 KiB
values (cut 6).

## Workloads

- **Data:** 1,000,000 keys, `key:1` to `key:1000000`, with 64-byte values, loaded by
  `coreshard-loadgen --preload` before every repetition; `DBSIZE` must then match.
- **Mixes** (`bench/workloads.yaml`): A is 50% GET, 50% SET; B 95% GET, 5% SET; C 100% GET; M an
  MGET of 10 keys.
- **Keys:** uniform, or Zipf with θ 0.9 or 0.99. memtier draws Zipf keys with `--key-zipf-exp`;
  coreshard-loadgen with YCSB's generator (spec M6 task 3). Both make the key of rank r about
  1/r^θ as likely as the most frequent one.
- **Connections:** 32 in total, from 8 client threads: 8 per server thread at 4 cores
  (spec §8: at least 8, so `SO_REUSEPORT` spreads them evenly).
- **Pipelining:** depth 16 for peak throughput, depth 1 for latency (spec §8).

## Method

1. **Every repetition starts from scratch:** the system is started pinned with `taskset`, the
   keys are preloaded, a 10 s warm-up runs, then the 60 s measured run, then the system is
   stopped with SIGTERM. Each point repeats 5 times; a figure shows the median, with bars from
   the lowest to the highest run.
2. **Throughput is measured closed loop with memtier** (spec §8 Method 4), as many requests in
   flight as the pipeline allows. N × Redis runs one memtier per instance, side by side, each on
   its share of the client vCPUs, and adds their throughputs.
3. **Latency is measured open loop with coreshard-loadgen only** (spec §8 Method 5), at 10, 30,
   50, 70, 80, 90 and 95% of the system's closed-loop peak with the same connections at the same
   depth, which an open-loop run at depth 1 can't exceed. A closed-loop run's latency is never
   reported: a client that waits for each reply sends less exactly when the server stalls, and
   so leaves the worst latencies out (coordinated omission).
4. **The order is random** (spec §8 Method 6): the repetitions are shuffled with the matrix's
   seed, so slow drift, from heat or a background task, is spread over every system instead of
   landing on one. Open-loop points run after every closed-loop point, because their rates come
   from the closed-loop peaks.
5. **Invalid runs are rerun** (spec §8 Method 7): a repetition counts only with zero errors,
   every client thread under 90% CPU (else the client is the bottleneck), coreshard-loadgen's
   send-lag p99 under 1 ms and a server that is still up and stops cleanly. A failed repetition
   runs again, up to 3 times; one that still fails is left out of the figures and counted in
   their notes.
6. **Everything is kept** (spec §8 Method 8): each repetition's directory under
   `results/raw/<run-id>/points/` holds the exact command lines, the server's log, memtier's or
   coreshard-loadgen's raw output (JSON, and `.hgrm` latency histograms) and `result.json`;
   `run.json` holds the settings, the order and the machine.

## The load generator

`tools/loadgen` (`coreshard-loadgen`, spec M6 task 2) runs T threads, each with its own epoll
instance and C connections. In open-loop mode each connection follows its own Poisson schedule
at R / (T × C) requests per second, fixed by the seed alone. A request goes out at its intended
time, or as soon after it as the connection's pipeline has room, and its latency is reply time
minus *intended* send time, so a request held back by a stalled server is charged for the wait:
the correction for coordinated omission that wrk2 makes. Each thread records into its own
HdrHistogram; the main thread merges them when the run ends and writes a JSON summary and the
`.hgrm` percentile distribution.

Two self-checks (spec M6 task 4):

- **Send lag**, actual minus intended send time, leaving out waits for a full pipeline (those
  belong to the server, and latency already counts them), is what the generator itself added.
  A run whose send-lag p99 exceeds 1 ms is invalid, and so is one with a thread above 90% CPU
  or a request due in the window that never completed.
- **Agreement with memtier at low load:** the `validate` group measures one low rate (1,000
  requests/s over 4 connections, both tools on the same client CPU) with both tools, and the
  p50s must agree within about 10%. memtier starts a request's clock when it sends it, so for
  this check coreshard-loadgen also times every request from its send (`latency_from_send_us`
  in its JSON). Its own latency, F2's, starts at the intended send time and so also counts the
  generator's send lag: at a load this low the thread sleeps between requests and takes tens of
  microseconds to wake for each one, so that p50 sits above memtier's (the table shows both).
  `make bench-validate` runs this check alone, in about 15 minutes.

The correction itself is tested: `tests/integration/test_loadgen.py` freezes the server for
300 ms during a run, and the stall must reach the p99, not only the few requests in flight.

<!-- generated:validation -->
_Not run yet: `make bench-all` fills this in._
<!-- /generated:validation -->

## Results

<!-- generated:run -->
_Not run yet._
<!-- /generated:run -->

### F1: throughput against cores

Workload B, uniform keys, memtier at pipeline depth 16, every system on 1, 2 and 4 cores.
Scaling efficiency is T(n) ÷ (n × T(1)).

<!-- generated:F1 -->
_Not run yet._
<!-- /generated:F1 -->

<!-- generated:headline -->
_Not run yet._
<!-- /generated:headline -->

### F2: latency against offered load

Four cores, workload B, uniform keys, coreshard-loadgen open loop at depth 1.

<!-- generated:F2 -->
_Not run yet._
<!-- /generated:F2 -->

### F3: throughput against key skew

Four cores, workload B, memtier at depth 16; the uniform points are F1's.

<!-- generated:F3 -->
_Not run yet._
<!-- /generated:F3 -->

### What a cross-shard hop costs

Workload C (one GET) against workload M (an MGET of 10 keys), memtier at depth 16. In `sn` mode
on 4 shards an MGET's keys mostly live on other shards, so it fans out to several; comparing keys
per second shows what the fan-out costs next to the single-key path.

<!-- generated:hop -->
_Not run yet._
<!-- /generated:hop -->

### F4: insert latency while the table grows

`build/release/bench/micro/dict_bench --benchmark_filter=Growth`: 10M inserts into an empty
table, every insert timed, once per table, pinned to one vCPU.

<!-- generated:F4 -->
_Not run yet._
<!-- /generated:F4 -->

### F5: memory per key

`bench/memory_per_key.py --keys 10000000`: the same 10M keys loaded into coreshard
(`--threads 1`) and into Redis, one server at a time.

<!-- generated:F5 -->
_Not run yet._
<!-- /generated:F5 -->

### F6: where the time goes

The flame graph of the `sn` hot path comes with M7's profiling.

## What to expect, and why

Spec §8 lists results to expect and to explain rather than hide. These are the hypotheses the run
tests; what it found replaces them once it is in.

- **N × Redis may beat coreshard on single-key workloads.** With uniform keys on N shards,
  1 − 1/N of coreshard's requests cross to another core (75% at 4 shards), while client-side
  sharding sends every request straight to its owner. The price is that clients must know the
  topology, and an MGET spanning instances becomes the client's problem.
- **Heavy skew makes the hottest shard the bottleneck in `sn` mode,** and makes the hottest
  stripes contended in `locked` mode. Which degrades first is an empirical question: F3.
- **Redis with I/O threads stops scaling once its one data thread is busy;** the I/O threads
  only take the socket work off it.

## Caveats

- **WSL2 and loopback:** clients and servers share one machine's caches, memory bandwidth and
  network stack, and every request crosses the loopback interface twice. Absolute numbers would
  differ on separate machines; the comparisons between systems measured the same way are what
  this page is for. Every number comes with its spread.
- **Hybrid cores under Hyper-V:** see Hardware. A run that lands on efficiency cores is slower,
  which shows up as spread, not as bias, because the order of the runs is random.
- **Two Zipf generators:** memtier's (throughput, F3) and YCSB's (coreshard-loadgen) are not the
  same code, so a Zipf point measured with both would not match exactly.
- **One growth run and one memory run per table and server:** F4 and F5 repeat M5's method and
  are not medians of five.

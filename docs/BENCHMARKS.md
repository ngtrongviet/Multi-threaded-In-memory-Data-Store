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
| `make bench-validate` | the `validate` group alone: coreshard-loadgen against memtier at 1,000 requests/s, both timed from the send | 15 min |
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
- **Quiet machine** (spec §8 Method 2): on the charger, with Windows' processor boost turned
  off, browsers closed and the laptop left alone for the whole run; Windows Update paused; a
  fixed `processors` and `memory` in `.wslconfig`. With boost on, the same configurations ran
  1.44 to 1.82 times faster but varied far more from run to run (the headline's coefficient of
  variation was 11.8%, against 2.1% with boost off), because how long a core holds its boost
  clock depends on heat and on what else is running. With boost off every core stays at or below
  its base clock: steadier, and slower than this laptop can go. `results/ENVIRONMENT.md` has the
  settings.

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

**What the check found.** The first full run compared two clocks, coreshard-loadgen's from the
intended send against memtier's from the send, and came out 24.2% apart; the send lag (p50 33 µs)
was most of the gap (`docs/TESTING.md`, bug 3). Timed the same way and on the same CPU, the
medians came out 12.5% apart in a check run and 14.6% in the final run, coreshard-loadgen
reading lower: not within 10%. memtier can't settle it more finely here. Its latencies come in
8 µs steps (the smallest buckets of its histogram, and a percentile reads as the top of its
bucket), and its own runs spread from 159 to 223 µs within one session, while
coreshard-loadgen's stayed between 148 and 150 µs, below memtier's fastest. So this page counts
coreshard-loadgen as validated to within memtier's own run-to-run spread, not to 10%. Part of
the difference is likely where each tool stops its clock: coreshard-loadgen as soon as epoll
reports the reply, memtier after its event loop has read and parsed it.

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

- **`locked` scales; `sn` barely does.** From 1 to 4 cores, `locked` goes from 590k to 1.39M
  requests/s (scaling efficiency 0.59) and `sn` from 610k to 792k (0.32), about what Redis with
  4 I/O threads serves (796k). In `sn` mode 1 − 1/N of the requests belong to another shard
  (half at 2 cores, three quarters at 4): each travels to its owner and back through a queue,
  and every loop pass that sends to another shard also writes to its eventfd to wake it. In
  `locked` mode a request is served by the thread that read it. The hop table below measures
  the difference; M7 profiles it.
- **Redis with I/O threads stays flat** (773k, 755k and 796k at 1, 2 and 4 cores): its one data
  thread is the limit. N × Redis, which needs no coordination, reaches 1.30M on 2 instances but
  only 1.24M on 4.
- **At 4 cores, 12 of the 14 vCPUs are busy** (4 servers, 8 client threads), so Windows has to
  run some of them on efficiency cores (Hardware): likely why nothing scales well from 2 to 4
  here, N × Redis included.

### F2: latency against offered load

Four cores, workload B, uniform keys, coreshard-loadgen open loop at depth 1.

<!-- generated:F2 -->
_Not run yet._
<!-- /generated:F2 -->

- **Up to 70% of each system's peak, p99 stays near 2 ms** (`sn` 2 ms, `locked` 1.81 ms, Redis
  2.18 ms at 70%) and p50 rises slowly. At a light load `locked` answers fastest (p50 139 µs at
  10%, against 208 µs for `sn` and 223 µs for Redis): in `sn` mode most requests wait for another
  shard.
- **From 80% on, queues build.** At 95%, p99 reaches 19.1 ms for `sn`, 16.3 ms for Redis and
  240 ms for `locked`. With 5% of capacity spare, the backlog from a stall takes about 19 times
  the stall's length to drain.
- **p99.9 is mostly the machine.** It jumps by an order of magnitude between neighbouring loads
  and between runs (`locked` at 95%: p99 1.25 s in the first full run, 240 ms in the final one),
  and Redis shows the same. A 60 s run's slowest 0.1% is a few hundred to a few thousand
  requests (558 for `sn` at 10%, 8,119 for `locked` at 95%), so a few short pauses, likely of the
  virtual machine itself, decide it. Compare systems by p50, and by p99 up to about 80%.
- **F2's latency includes coreshard-loadgen's own send lag,** about 30 µs at p50 (the validation
  table): its clock starts at each request's intended send time, as spec M6 task 2 asks.

### F3: throughput against key skew

Four cores, workload B, memtier at depth 16; the uniform points are F1's.

<!-- generated:F3 -->
_Not run yet._
<!-- /generated:F3 -->

- **Skew up to θ = 0.99 slows nothing down.** `sn` gains 1.0% and 1.4% at θ 0.9 and 0.99, Redis
  0.2% and 1.7%; `locked` gains 8.9% and 13.3%, likely because the hottest keys stay in cache
  while no stripe is yet hot enough to contend.
- **Spec §8's harder case, θ ≥ 1.2, was cut** (§12 cut 5), so whether `sn`'s hottest shard or
  `locked`'s hottest stripe gives out first stays open.

### What a cross-shard hop costs

Workload C (one GET) against workload M (an MGET of 10 keys), memtier at depth 16. In `sn` mode
on 4 shards an MGET's keys mostly live on other shards, so it fans out to several; comparing keys
per second shows what the fan-out costs next to the single-key path.

<!-- generated:hop -->
_Not run yet._
<!-- /generated:hop -->

- **In `sn` mode, MGETs of 10 keys move 1.51 times as many keys per second as single GETs:** the
  router sends each shard one message with all of its keys, so a hop's cost is shared by several
  keys. **In `locked` mode they move only 0.53 times as many:** an MGET takes all of its keys'
  stripes at once, in ascending order so that threads can't deadlock, and with 4 threads doing
  that, they wait for one another. Redis, with no locks and no hops, gains most from batching
  (2.88).
- **The single-key path:** at 4 cores `sn` serves 0.54 times `locked`'s GETs per second (820k
  against 1.52M): the hop's price.

### F4: insert latency while the table grows

`build/release/bench/micro/dict_bench --benchmark_filter=Growth`: 10M inserts into an empty
table, every insert timed, once per table, pinned to one vCPU.

<!-- generated:F4 -->
_Not run yet._
<!-- /generated:F4 -->

- **Dict's worst insert takes 1.67 ms; the others' about a second** (`std::unordered_map`
  1.01 s, `absl::flat_hash_map` 1.17 s), when they double their table and move every key at
  once. Dict moves one bucket per operation instead, so no single insert pays for a whole rehash.
- **The price is a slower common case:** Dict's p99 is 5.92 µs and its p99.9 40.5 µs, against
  1.95 µs and 3.29 µs for `std::unordered_map` and 630 ns and 915 ns for absl. While the table
  grows, a rehash is under way nearly all the time, and then every insert also moves a bucket
  and a lookup may have to search both tables.
- **One run each:** Dict's maximum was 24.8 ms in the first full run. A maximum is one event, so
  its order of magnitude is the result, not its value.

### F5: memory per key

`bench/memory_per_key.py --keys 10000000`: the same 10M keys loaded into coreshard
(`--threads 1`) and into Redis, one server at a time.

<!-- generated:F5 -->
_Not run yet._
<!-- /generated:F5 -->

- **coreshard needs 206 bytes per key, 40% more than Redis's 147** (146 by Redis's own count).
  Each coreshard key is an 88-byte `Entry` (its hash, the key's and the value's `std::string`,
  the expiry and the chain pointer) in an allocation of its own, plus the 64-byte value in a
  second one; the 14-byte key fits in `std::string`'s inline buffer. glibc's chunks for those
  are 96 and 80 bytes, and the bucket array adds 13 more at 10M keys (2^24 buckets of 8 bytes):
  about 189 bytes. The rest is likely the previous bucket array, kept until an incremental
  rehash finishes, and the allocator's free space. Redis packs a key's parts more tightly.

### F6: where the time goes

The flame graph of the `sn` hot path comes with M7's profiling.

## What the run found

Spec §8 listed results to expect and to explain rather than hide:

- **"N × Redis may beat coreshard on single-key workloads": against `sn`, yes.** With uniform
  keys on N shards, 1 − 1/N of `sn`'s requests cross to another core, while client-side sharding
  sends each straight to its owner. N × Redis beats `sn` at 2 and 4 cores; `locked` is 20.5%
  slower than it at 2 cores and 12.1% faster at 4. The price of client-side sharding is that
  clients must know the topology, and an MGET spanning instances becomes theirs to split.
- **"Heavy skew makes the hottest shard the bottleneck in `sn` mode": not tested** at θ ≥ 1.2
  (cut 5). Up to θ = 0.99 neither design slows down (F3).
- **"Redis with I/O threads stops scaling once its one data thread is busy": confirmed.** It
  serves 773k, 755k and 796k requests/s at 1, 2 and 4 cores.

**The same matrix, run twice.** The first full run (`20261225-215038-all-36c7e12`) and the final
one (`20261227-093557-all-6313f32`) ran a day apart; the code between them changed only the
validation check. Of 26 throughput medians (F1, F3, the hop table and F2's peaks), 25 moved by
less than 3% and the largest by 4.1% (`locked`, 4 cores); the tails moved far more (F2). Only
the final run's raw output is committed: both would pass spec §6's ~50 MB for `results/raw/`.

## Caveats

- **WSL2 and loopback:** clients and servers share one machine's caches, memory bandwidth and
  network stack, and every request crosses the loopback interface twice. Absolute numbers would
  differ on separate machines; the comparisons between systems measured the same way are what
  this page is for. Every number comes with its spread.
- **Hybrid cores under Hyper-V:** see Hardware. A run that lands on efficiency cores is slower,
  which shows up as spread, not as bias, because the order of the runs is random.
- **Boost off:** with the processor's boost turned off (Hardware), every absolute number is lower
  than this laptop's best; what the setting buys is comparisons that repeat.
- **Tails beyond p99:** they change between runs far more than the medians do (F2).
- **The memtier cross-check is only as fine as memtier here:** 8 µs steps, and a 159–223 µs
  spread between its own runs (The load generator).
- **Two Zipf generators:** memtier's (throughput, F3) and YCSB's (coreshard-loadgen) are not the
  same code, so a Zipf point measured with both would not match exactly.
- **One growth run and one memory run per table and server:** F4 and F5 repeat M5's method and
  are not medians of five.

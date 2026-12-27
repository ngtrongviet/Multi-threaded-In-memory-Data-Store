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
| `make figures` | the figures and tables again, from the newest full run (F6 from the newest profile run) | 10 s |
| `make profile` | F6, the flame graph, and system calls per request (`bench/profiling.py`), then `make figures` | 3 min |
| `make bench-opt` | M7's candidate optimisations against coreshard sn, and their table in [OPTIMISATIONS.md](OPTIMISATIONS.md) (`bench/optimisations.py`) | 75 min |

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
| Tool | Clock starts at | p50 at the same low load (median) | Range over runs | Runs |
| --- | --- | --- | --- | --- |
| memtier, --rate-limiting | its send | 175 µs | 159 µs to 223 µs | 5 |
| coreshard-loadgen, open loop | its send | 150 µs | 148 µs to 150 µs | 5 |
| coreshard-loadgen, open loop | the intended send (F2's clock) | 182 µs | 179 µs to 183 µs | 5 |

At 1,000 requests/s, both timed from the send, the medians are more than 10% apart: coreshard-loadgen's p50 is 14.6% below memtier's. memtier's own runs ranged from 159 µs to 223 µs, coreshard-loadgen's from 148 µs to 150 µs. F2's clock starts at the intended send instead, so it also counts coreshard-loadgen's own send lag (p50 27.1 µs here).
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
Run `20261227-093557-all-6313f32` (profile `all`, commit `6313f32`): 245 repetitions, 0 invalid after retries. Versions: coreshard-server 0.0.1 (RelWithDebInfo, GNU 13.3.0); memtier_benchmark v=2.6.2 sha=00000000:0 bits=64 libevent=2.1.12-stable openssl=OpenSSL 3.0.13 30 Jan 2024 prometheus=yes; Redis server v=8.12.2 sha=00000000:1 malloc=jemalloc-5.3.0 bits=64 build=45cb64290a692cbf; Python 3.12.3, PyYAML 6.0.3.
<!-- /generated:run -->

### F1: throughput against cores

Workload B, uniform keys, memtier at pipeline depth 16, every system on 1, 2 and 4 cores.
Scaling efficiency is T(n) ÷ (n × T(1)).

<!-- generated:F1 -->
![F1](../results/figures/F1_throughput_vs_cores.png)

| System | Cores | Throughput (req/s, median) | Range | Scaling efficiency | Runs |
| --- | --- | --- | --- | --- | --- |
| coreshard sn | 1 | 609,666 | 605,521 to 617,437 | 1.00 | 5 |
| coreshard sn | 2 | 656,389 | 641,687 to 674,049 | 0.54 | 5 |
| coreshard sn | 4 | 791,546 | 777,447 to 813,689 | 0.32 | 5 |
| coreshard locked | 1 | 590,001 | 587,764 to 594,424 | 1.00 | 5 |
| coreshard locked | 2 | 1,036,503 | 1,014,250 to 1,067,395 | 0.88 | 5 |
| coreshard locked | 4 | 1,391,686 | 1,376,463 to 1,483,842 | 0.59 | 5 |
| Redis 8.12.2, io-threads = cores | 1 | 773,163 | 757,332 to 781,205 | 1.00 | 5 |
| Redis 8.12.2, io-threads = cores | 2 | 754,540 | 752,913 to 761,533 | 0.49 | 5 |
| Redis 8.12.2, io-threads = cores | 4 | 796,176 | 793,241 to 814,842 | 0.26 | 5 |
| N × Redis 8.12.2 (client-side sharding) | 1 | 773,163 | 757,332 to 781,205 | 1.00 | 5 |
| N × Redis 8.12.2 (client-side sharding) | 2 | 1,303,135 | 1,270,156 to 1,322,318 | 0.84 | 5 |
| N × Redis 8.12.2 (client-side sharding) | 4 | 1,241,830 | 1,210,410 to 1,245,802 | 0.40 | 5 |
<!-- /generated:F1 -->

<!-- generated:headline -->
coreshard sn, 4 cores, workload B (the F1 headline): 791,546 requests/s median over 5 runs, coefficient of variation 1.9% (under 5%: repeatable).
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
![F2](../results/figures/F2_latency_vs_load.png)

| System | Load | Offered (req/s) | Completed (req/s) | p50 | p99 | p99.9 | Runs |
| --- | --- | --- | --- | --- | --- | --- | --- |
| coreshard sn | 10% | 9,295 | 9,294 | 208 µs | 443 µs | 697 µs | 5 |
| coreshard sn | 30% | 27,886 | 27,888 | 269 µs | 721 µs | 1.11 ms | 5 |
| coreshard sn | 50% | 46,477 | 46,466 | 335 µs | 1.16 ms | 1.9 ms | 5 |
| coreshard sn | 70% | 65,067 | 65,070 | 443 µs | 2 ms | 21.9 ms | 5 |
| coreshard sn | 80% | 74,363 | 74,351 | 569 µs | 3.24 ms | 10.9 ms | 5 |
| coreshard sn | 90% | 83,658 | 83,623 | 781 µs | 10.2 ms | 39.3 ms | 5 |
| coreshard sn | 95% | 88,306 | 88,289 | 973 µs | 19.1 ms | 41.7 ms | 5 |
| coreshard sn | peak (closed loop, depth 1) | - | 92,953 | - | - | - | 5 |
| coreshard locked | 10% | 14,246 | 14,251 | 139 µs | 306 µs | 452 µs | 5 |
| coreshard locked | 30% | 42,738 | 42,731 | 199 µs | 537 µs | 814 µs | 5 |
| coreshard locked | 50% | 71,230 | 71,222 | 257 µs | 979 µs | 20.2 ms | 5 |
| coreshard locked | 70% | 99,722 | 99,696 | 344 µs | 1.81 ms | 4.53 ms | 5 |
| coreshard locked | 80% | 113,968 | 113,936 | 394 µs | 8.78 ms | 45.4 ms | 5 |
| coreshard locked | 90% | 128,214 | 128,173 | 519 µs | 48.8 ms | 102 ms | 5 |
| coreshard locked | 95% | 135,337 | 135,310 | 706 µs | 240 ms | 334 ms | 5 |
| coreshard locked | peak (closed loop, depth 1) | - | 142,460 | - | - | - | 5 |
| Redis 8.12.2, io-threads = cores | 10% | 7,500 | 7,505 | 223 µs | 453 µs | 678 µs | 5 |
| Redis 8.12.2, io-threads = cores | 30% | 22,499 | 22,497 | 296 µs | 759 µs | 1.39 ms | 5 |
| Redis 8.12.2, io-threads = cores | 50% | 37,498 | 37,506 | 376 µs | 1.23 ms | 2.08 ms | 5 |
| Redis 8.12.2, io-threads = cores | 70% | 52,497 | 52,492 | 480 µs | 2.18 ms | 3.86 ms | 5 |
| Redis 8.12.2, io-threads = cores | 80% | 59,997 | 59,996 | 594 µs | 3.49 ms | 8.72 ms | 5 |
| Redis 8.12.2, io-threads = cores | 90% | 67,496 | 67,495 | 784 µs | 6.43 ms | 30.8 ms | 5 |
| Redis 8.12.2, io-threads = cores | 95% | 71,246 | 71,239 | 851 µs | 16.3 ms | 43.1 ms | 5 |
| Redis 8.12.2, io-threads = cores | peak (closed loop, depth 1) | - | 74,996 | - | - | - | 5 |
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
![F3](../results/figures/F3_throughput_vs_zipf.png)

| System | Keys | Throughput (req/s, median) | Range | Runs |
| --- | --- | --- | --- | --- |
| coreshard sn | uniform | 791,546 | 777,447 to 813,689 | 5 |
| coreshard sn | Zipf 0.9 | 799,531 | 778,696 to 817,048 | 5 |
| coreshard sn | Zipf 0.99 | 802,619 | 795,006 to 808,700 | 5 |
| coreshard locked | uniform | 1,391,686 | 1,376,463 to 1,483,842 | 5 |
| coreshard locked | Zipf 0.9 | 1,514,985 | 1,420,723 to 1,546,580 | 5 |
| coreshard locked | Zipf 0.99 | 1,576,683 | 1,520,541 to 1,584,537 | 5 |
| Redis 8.12.2, io-threads = cores | uniform | 796,176 | 793,241 to 814,842 | 5 |
| Redis 8.12.2, io-threads = cores | Zipf 0.9 | 797,422 | 795,488 to 812,702 | 5 |
| Redis 8.12.2, io-threads = cores | Zipf 0.99 | 809,601 | 803,882 to 812,445 | 5 |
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
| System | Cores | GET (req/s) | MGET of 10 (req/s) | MGET keys/s | MGET keys/s ÷ GET keys/s |
| --- | --- | --- | --- | --- | --- |
| coreshard sn | 4 | 819,640 | 123,549 | 1,235,494 | 1.51 |
| coreshard locked | 4 | 1,515,383 | 79,583 | 795,831 | 0.53 |
| Redis 8.12.2, io-threads = cores | 4 | 813,748 | 233,998 | 2,339,975 | 2.88 |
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
![F4](../results/figures/F4_growth_latency.png)

| Table | p50 | p99 | p99.9 | max |
| --- | --- | --- | --- | --- |
| Dict | 649 ns | 5.92 µs | 40.5 µs | 1.67 ms |
| std::unordered_map | 498 ns | 1.95 µs | 3.29 µs | 1.01 s |
| absl::flat_hash_map | 279 ns | 630 ns | 915 ns | 1.17 s |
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
![F5](../results/figures/F5_memory_per_key.png)

| Server and measure | Bytes per key |
| --- | --- |
| coreshard (RSS) | 206 |
| Redis 8.12.2 (RSS) | 147 |
| Redis 8.12.2 (used_memory) | 146 |
<!-- /generated:F5 -->

- **coreshard needs 206 bytes per key, 40% more than Redis's 147** (146 by Redis's own count).
  Each coreshard key is an 88-byte `Entry` (its hash, the key's and the value's `std::string`,
  the expiry and the chain pointer) in an allocation of its own, plus the 64-byte value in a
  second one; the 14-byte key fits in `std::string`'s inline buffer. glibc's chunks for those
  are 96 and 80 bytes, and the bucket array adds 13 more at 10M keys (2^24 buckets of 8 bytes):
  about 189 bytes. The rest is likely the previous bucket array, kept until an incremental
  rehash finishes, and the allocator's free space. Redis packs a key's parts more tightly.

### F6: where the time goes

`make profile` (`bench/profiling.py`) runs the F1 headline configuration and samples every
server thread with `perf record -F 999 -e cpu-clock -g -p <pid> -- sleep 30` while memtier drives
it; `bench/plot.py` draws the folded stacks with FlameGraph's `flamegraph.pl`. It also needs
`perf` built for the WSL2 kernel, FlameGraph and `strace` (spec §9 step 4). Opened on its own in
a browser, the SVG zooms into a function when clicked. What the profile shows, and what changed
because of it, is in [OPTIMISATIONS.md](OPTIMISATIONS.md).

<!-- generated:F6 -->
![F6](../results/figures/F6_flame.svg)

Run `20261228-084934-profile-27af504`: coreshard-sn.c4.B.uniform.memtier.p16.t8x32, 728,543 requests/s while perf sampled every server thread at 999 Hz for 30 s (104.3 s of CPU time). Each box is a function, as wide as its share of the CPU time, above the function that called it; kernel functions end in `_[k]`. The analysis is in [OPTIMISATIONS.md](./OPTIMISATIONS.md).
<!-- /generated:F6 -->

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

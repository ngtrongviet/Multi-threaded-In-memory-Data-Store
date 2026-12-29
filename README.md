# coreshard

[![build](https://img.shields.io/github/check-runs/ngtrongviet/Multi-threaded-In-memory-Data-Store/main?nameFilter=GCC%2013%20release&label=build)](https://github.com/ngtrongviet/Multi-threaded-In-memory-Data-Store/actions/workflows/ci.yml?query=branch%3Amain)
[![asan + ubsan](https://img.shields.io/github/check-runs/ngtrongviet/Multi-threaded-In-memory-Data-Store/main?nameFilter=Clang%2018%20asan%20%2B%20format%20%2B%20tidy&label=asan%20%2B%20ubsan)](https://github.com/ngtrongviet/Multi-threaded-In-memory-Data-Store/actions/workflows/ci.yml?query=branch%3Amain)
[![tsan](https://img.shields.io/github/check-runs/ngtrongviet/Multi-threaded-In-memory-Data-Store/main?nameFilter=Clang%2018%20tsan&label=tsan)](https://github.com/ngtrongviet/Multi-threaded-In-memory-Data-Store/actions/workflows/ci.yml?query=branch%3Amain)
[![difftest](https://img.shields.io/github/check-runs/ngtrongviet/Multi-threaded-In-memory-Data-Store/main?nameFilter=Difftest%20vs%20Redis%208.12.2&label=difftest)](https://github.com/ngtrongviet/Multi-threaded-In-memory-Data-Store/actions/workflows/difftest.yml?query=branch%3Amain)

coreshard is a Redis-compatible in-memory key-value server in C++20, built to measure two ways
for the cores of one machine to share a keyspace. In shared-nothing mode (`sn`) each core's
thread owns one shard of the keys and reaches the other shards' keys by message, over lock-free
rings. In `locked` mode every thread serves every key, from one table behind 64 mutexes per
thread. Everything else is the same code, so the benchmarks compare that one choice. coreshard
speaks RESP2: `redis-cli`, `redis-py` and `memtier_benchmark` work against it unchanged. The
result, from the final benchmark run:

<!-- generated:readme-headline -->
With 4 server cores on workload B (95% GET, 5% SET over 1M keys), coreshard locked serves 1.39M requests/s, 1.75 times Redis 8.12.2 with I/O threads (796k); N × Redis 1.24M, coreshard sn 792k (medians of 5 runs, run `20261227-093557-all-6313f32`).
<!-- /generated:readme-headline -->

On single-key traffic the striped locks win. With uniform keys, three in four of `sn`'s requests
belong to another core's shard and travel there and back through the rings: at 4 cores `sn`
serves 0.54 times `locked`'s GETs per second. Batching turns that round. An MGET sends each
shard all of its keys in one message, so in MGETs of 10 keys `sn` moves 1.51 times as many keys
per second as in single GETs, while `locked`, which must hold all of an MGET's stripes at once,
moves 0.53 times as many: on MGETs `sn` is the faster of the two
([what a hop costs](docs/BENCHMARKS.md#what-a-cross-shard-hop-costs)).

![Throughput against server cores, workload B: coreshard in both modes, Redis with I/O threads and N Redis instances](results/figures/F1_throughput_vs_cores.png)

## Results

<!-- generated:readme-results -->
| System | Peak throughput (req/s) | p99 at 70% load | 70% load (req/s) |
| --- | ---: | ---: | ---: |
| coreshard locked | 1,391,686 | 1.81 ms | 99,722 |
| N × Redis 8.12.2 (client-side sharding) | 1,241,830 | - | - |
| Redis 8.12.2, io-threads = cores | 796,176 | 2.18 ms | 52,497 |
| coreshard sn | 791,546 | 2 ms | 65,067 |

Run `20261227-093557-all-6313f32`. Peak: memtier, closed loop, pipeline depth 16, 4 server cores, workload B over 1M uniformly chosen keys, the median of each system's runs (F1). p99: coreshard-loadgen, open loop at depth 1 on 4 server cores, at 70% of each system's own closed-loop peak at depth 1, timed from each request's intended send (F2). A dash: no latency runs; F2 compares the other systems.
<!-- /generated:readme-results -->

![p50, p99 and p99.9 latency against offered load at 4 server cores](results/figures/F2_latency_vs_load.png)

**Reproduce:** `make bench-all` runs the whole benchmark matrix and then regenerates every
figure and table (about 5.5 hours on this laptop; it needs `memtier_benchmark` and Redis, as
[`docs/BENCHMARKS.md`](docs/BENCHMARKS.md#reproduce) lists). `make figures` regenerates them from
the raw data committed in `results/raw/`, in about 10 seconds.

## Quickstart

![Demo: coreshard with 4 shards, a cross-shard MGET from redis-cli, then make bench-quick](docs/demo.gif)

The demo above is [`tools/demo.sh`](tools/demo.sh), recorded with asciinema as
[`docs/demo.cast`](docs/demo.cast) (`asciinema play docs/demo.cast` replays it in a terminal);
pauses longer than 3 s, most of bench-quick's 2 minutes, are cut to 3 s.

Needs Ubuntu 24.04 (native or WSL2) with GCC 13, Clang 18, CMake 3.28+ and Ninja; the install
step in [`.github/workflows/ci.yml`](.github/workflows/ci.yml) lists the exact packages.

```bash
cmake --workflow --preset release                     # configure, build and run the unit tests
./build/release/coreshard-server --mode=sn --threads 4  # 4 shards on port 7379
```

From another terminal (`redis-cli` comes with the `redis-tools` package):

```console
$ redis-cli -p 7379 MSET user:1 alice user:2 bob user:3 carol
OK
$ redis-cli -p 7379 MGET user:1 user:2 user:3 nobody
1) "alice"
2) "bob"
3) "carol"
4) (nil)
```

With 4 shards, `user:1`, `user:2` and `user:3` belong to shards 1, 3 and 2, so that MGET is
split into one part per shard and its replies are put back in key order.

Commands: `GET SET MGET MSET INCR DECR INCRBY DECRBY APPEND STRLEN` (`SET` takes `EX`, `PX`, `NX`
and `XX`), `DEL EXISTS EXPIRE PEXPIRE TTL PTTL PERSIST DBSIZE FLUSHALL` and `PING ECHO QUIT
SELECT 0`, plus the `COMMAND`, `CONFIG GET`, `CLIENT SETNAME`/`SETINFO` and `INFO` stubs that
clients send when they connect.

`make bench-quick` (2 minutes; it needs `memtier_benchmark`) starts a server of its own, `sn` on 4
cores, and prints one `bench-quick:` line per point. The other builds:
`cmake --workflow --preset asan` (ASan + UBSan), `tsan` and `debug`; `make test` is the release
workflow above.

## Design

```mermaid
flowchart LR
    CL["Clients: redis-cli, redis-py, memtier, coreshard-loadgen"] -->|"TCP :7379"| RP["Kernel SO_REUSEPORT spreads new connections"]
    RP --> A0
    RP --> A1
    subgraph SH0["Shard 0 thread, pinned to core 0"]
        A0["epoll loop: accept, recv, parse"] --> R0{"Which shard owns the key?"}
        R0 -->|"shard 0"| ST0[("Store 0: Dict + expiry heap")]
        ST0 --> OUT0["Ordered reply slots, then send()"]
    end
    subgraph SH1["Shard 1 thread, pinned to core 1"]
        A1["epoll loop: accept, recv, parse"]
        X1["Execute forwarded request"] --> ST1[("Store 1: Dict + expiry heap")]
    end
    R0 -->|"shard 1: Request on SPSC 0 to 1, eventfd wake"| X1
    X1 -->|"Response on SPSC 1 to 0, eventfd wake"| OUT0
```

- **One event loop per core.** Each thread has its own epoll instance and listening socket on
  the same port (`SO_REUSEPORT`), and keeps every connection it accepts. In `sn` mode a key
  belongs to shard `(XXH3(key) >> 32) % N`; `locked` mode replaces the shards' stores with one
  table of 64·N mutex-protected stripes and changes nothing else.
- **Work for another shard travels as a message.** A Request (the command and copies of its
  arguments) goes over one of N × (N − 1) single-producer, single-consumer rings and the reply
  comes back as a Response; each loop iteration wakes each destination once, with one eventfd
  write. A multi-key command is split into one part per shard, and its replies are gathered: in
  key order for MGET, summed for DEL and EXISTS, acknowledged once for MSET.
- **Replies leave in request order.** Every connection keeps a queue of reply slots, and only
  completed slots at its head are sent, whatever order the shards answer in, so pipelining and
  scatter-gather can't reorder replies.
- **No thread ever waits for another.** A full ring spills into an overflow list, and past
  10,000 queued messages the shard stops reading its sockets, so TCP slows the clients down.
- **A table that never stops to resize.** Dict, a chained hash table built like Redis's, moves
  one bucket into its bigger array per operation (and more while idle) instead of all at once;
  keys expire lazily on access and actively from a min-heap of deadlines.

[`docs/DESIGN.md`](docs/DESIGN.md) has the components, the message types, the five invariants
and how each holds, the MGET sequence, and the trade-offs against Redis, Redis Cluster and
Dragonfly.

## Testing

Real Redis is the oracle. The differential test sends the same seeded random streams of
commands, pipelined and with awkward values (int64 limits, binary bytes, strings that only look
like numbers, wrong argument counts), to Redis 8.12.2 and to coreshard, and compares every reply.

- **Commands difftested:** 22 of the 27 that coreshard implements: all but QUIT, INFO (whose
  contents differ by design) and the three stubs that answer clients' start-up (COMMAND, CONFIG,
  CLIENT), which the integration tests cover instead. CI runs 20 seeds × 5,000 commands on one
  connection and 16 connections × 5,000 at once, in both modes on 1, 2 and 4 threads, and checks
  that a build with a planted bug is caught and minimised to at most three commands.
- **Sanitizers in CI:** ASan + UBSan (with LeakSanitizer) on the unit, integration and stress
  suites, and TSan on the unit and stress suites. A planted canary per sanitizer proves that each
  one was really on.
- **Fuzzing:** libFuzzer with ASan on the RESP parser, 60 s in CI.

CI runs all of this on every pull request and every push to `main`.

<!-- generated:readme-tests -->
Before v1.0, `make release-check` (run `20261229-012853-release-2167894`): 2,000,000 random commands sent to coreshard and to Redis 8.12.2 with no reply differing, 1,000,000 in each mode on 4 threads; the RESP parser fuzzed for 10 minutes (2,493,643 runs) with no crash; the stress suite and a SIGTERM during load, in both modes, all clean. Bugs found so far: 3, each logged in [`docs/TESTING.md`](docs/TESTING.md) with its minimised repro, cause and fix.
<!-- /generated:readme-tests -->

[`docs/TESTING.md`](docs/TESTING.md) has every layer, how to run it, and the bugs log.

## Benchmark method

Everything ran on one laptop (Intel Core Ultra 5 225H, 14 vCPUs) inside WSL2, over loopback, on
the charger with the processor's boost turned off: slower than the laptop's best, but
repeatable. Servers ran pinned to up to four vCPUs (2–5) and the load generators to eight others
(6–13). Throughput is closed loop, from memtier at pipeline depth 16. Latency is open loop, from
coreshard's own load generator at depth 1, timed from each request's intended send time, so that
requests queued behind a stall count (no coordinated omission); checked against memtier at low
load, it came within memtier's own run-to-run spread, though not within the spec's 10%. Every
point is 5 runs of 60 s after a 10 s warm-up, in a shuffled order, reported as the median with
its range. A run that fails a validity check (errors, send lag, a client thread above 90% CPU)
runs again, and every run's raw output is kept in `results/raw/`.
[`docs/BENCHMARKS.md`](docs/BENCHMARKS.md) has the hardware, every figure with its command, and
the caveats; [`docs/OPTIMISATIONS.md`](docs/OPTIMISATIONS.md) the profile and the four changes
tried (none kept); [`results/ENVIRONMENT.md`](results/ENVIRONMENT.md) the versions.

## Limitations and non-goals

Non-goals:

- **Other data types:** lists, hashes, sets, sorted sets.
- **Server features:** Lua, `MULTI`/`EXEC`, pub/sub, replication, clustering, TLS,
  AUTH/ACL, RESP3, `SCAN`/`KEYS`.
- **Multi-key atomicity across shards in `sn` mode:** each key's update is atomic, but an
  `MSET` or `DEL` spanning shards is not atomic as a whole. Redis Cluster refuses such
  commands with a `CROSSSLOT` error; coreshard runs them non-atomically and documents it. In
  `locked` mode every command is atomic.
- **Production hardening:** config files, daemonising, memory-fragmentation tuning.

Limitations:

- **Memory only:** no persistence and no eviction; the spec's optional AOF and `maxmemory`
  milestones were cut.
- **Measured costs:** a key takes 206 bytes against Redis's 147
  ([F5](docs/BENCHMARKS.md#f5-memory-per-key)), and while the table grows Dict's p99 insert is
  slower than `std::unordered_map`'s and absl's, the price of never pausing for a resize
  ([F4](docs/BENCHMARKS.md#f4-insert-latency-while-the-table-grows)).
- **One machine:** clients and servers share a laptop and its loopback interface, under
  Hyper-V; absolute numbers would differ on separate machines. Key skew was measured up to
  Zipf θ = 0.99 only.

## What I would do next

- **Make the hop cheaper.** Each forwarded request allocates a Request and a Response on the
  heap and copies its arguments, and in the profile `malloc` and `free` take 12.2% of the CPU
  time. Messages built in place in the rings' slots could avoid most of those allocations. Of
  the four changes measured in M7, prefetching forwarded keys came closest (4.5% more
  throughput, inside the spread) and mimalloc made the server slower
  ([OPTIMISATIONS.md](docs/OPTIMISATIONS.md)).
- **io_uring for the network path.** `sendto` takes 26.5% of the CPU time. io_uring would let a
  shard submit all of an iteration's sends with one system call; most of that time is the
  kernel's TCP work on loopback, which it would not remove, so it needs measuring like the rest.
- **Fibers, as Dragonfly uses,** so that a command spanning shards can be written as code that
  waits for each part, and a lock manager like the VLL scheme Dragonfly adopted, to make a
  cross-shard `MSET` atomic.
- **Beyond one laptop:** separate client and server machines, more cores, NUMA-aware placement of
  shards and their memory, and replication; in the benchmarks, skew from θ = 1.2 up, 1 KiB
  values, and Valkey and Dragonfly as baselines (all cut from the schedule).

## Licence

MIT. See [LICENSE](LICENSE).

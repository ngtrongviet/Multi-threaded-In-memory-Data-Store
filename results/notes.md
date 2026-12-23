# Notes: quick measurements between milestones

Informal numbers, taken to check one milestone's claim. The formal benchmarks (spec §6: preload,
warm-up, five 60 s runs, median and range, Redis baselines) come in M6 and go to `results/raw`
and `BENCHMARKS.md`. Each entry below names the commit, the server's `--version` line and the
exact commands.

## M3: locked mode on 1, 2 and 4 threads (memtier, uniform keys)

Definition of done: throughput rises from 1 to 2 to 4 threads with uniform keys. Each run starts
a fresh server pinned to the first N of 4 CPUs on different physical cores, preloads 100,000 keys
with 64-byte values, then runs memtier for 10 s on other cores: 50% GET, 50% SET, uniformly
random keys, 6 threads × 8 connections, no pipelining.

### 2026-12-22, commit 8e02e6d

- Server: `coreshard-server 0.0.1 (RelWithDebInfo, GNU 13.3.0)`, `--mode=locked --threads N --cpus` the first N of
  0,2,4,6 (physical cores 0,2,4,6).
- Load: `memtier_benchmark v=2.6.2 sha=00000000:0 bits=64 libevent=2.1.12-stable openssl=OpenSSL 3.0.13 30 Jan 2024 prometheus=yes`, `taskset -c 8-13`.
  Preload: `memtier_benchmark --ratio=1:0 --key-pattern=P:P --key-maximum=100000 -n allkeys -d 64 -t 1 -c 1`.
  Run: `memtier_benchmark -t 6 -c 8 --ratio=1:1 --key-pattern=R:R --key-maximum=100000 -d 64 --test-time=10 --distinct-client-seed`.

| Threads | Ops/s | vs 1 thread |
| --- | --- | --- |
| 1 | 192832 | 1.00x |
| 2 | 574168 | 2.98x |
| 4 | 772450 | 4.01x |

memtier's ALL STATS totals, as printed:

```text
Type         Ops/sec     Hits/sec   Misses/sec    Avg. Latency     p50 Latency     p99 Latency   p99.9 Latency       KB/sec 
Totals     192832.71     96415.21         0.00         0.24883         0.14300         0.43100         0.79900     20034.47     <- 1 thread(s)
Totals     574168.81    287083.31         0.00         0.08350         0.07900         0.24700         0.52700     59653.60     <- 2 thread(s)
Totals     772450.26    386224.18         0.00         0.06217         0.05500         0.20700         0.42300     80254.06     <- 4 thread(s)
```

## M5: Dict against std::unordered_map and absl::flat_hash_map; memory per key

Definition of done: the growth benchmark recorded for all three tables (p99.9 and max insert
latency), and memory per key at 10M keys (RSS ÷ keys) next to Redis's `used_memory` for the same
data. `build/release/bench/micro/dict_bench` runs pinned to one CPU: insert and find throughput
at 1K, 1M and 10M keys, and the latency of every insert while each table grows from empty to 10M
keys. Every table hashes with XXH3; keys are 14 bytes and values 8. `bench/memory_per_key.py`
loads 10M keys of 14 bytes with 64-byte values into coreshard (`--threads 1`), then into Redis,
one server at a time. One run of each: a check of the claim, not M6's benchmarks.

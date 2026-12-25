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

### 2026-12-24, commit 3136492

- Server: `coreshard-server 0.0.1 (RelWithDebInfo, GNU 13.3.0)`. dict_bench ran on CPU 2 (`taskset -c 2`).
- Machine: Intel(R) Core(TM) Ultra 5 225H, kernel 6.18.58.1-microsoft-standard-WSL2.

Throughput, millions of operations per second:

| Table | Insert 1K | Insert 1M | Insert 10M | Find 1K | Find 1M | Find 10M |
| --- | --- | --- | --- | --- | --- | --- |
| Dict | 11.58 | 1.10 | 0.73 | 93.28 | 1.92 | 1.51 |
| std::unordered_map | 11.25 | 0.90 | 0.53 | 52.82 | 1.79 | 1.27 |
| absl::flat_hash_map | 13.43 | 3.05 | 1.47 | 69.39 | 3.22 | 1.73 |

Growth from empty to 10M keys, latency of each insert:

| Table | p50 | p99 | p99.9 | max |
| --- | --- | --- | --- | --- |
| Dict | 957 ns | 5.58 µs | 75.3 µs | 5.19 ms |
| std::unordered_map | 930 ns | 4.08 µs | 34 µs | 2.65 s |
| absl::flat_hash_map | 349 ns | 930 ns | 1.41 µs | 1.48 s |

Memory per key: 10,000,000 keys of 14 bytes, values of 64 bytes.

| Server | RSS (MiB) | RSS per key (bytes) | used_memory per key (bytes) |
| --- | --- | --- | --- |
| coreshard-server 0.0.1 (--threads 1) | 2,006 | 210 | n/a |
| Redis 8.12.2 | 1,409 | 148 | 146 |

## M6: the CV numbers (memtier, workload B, uniform keys)

Spec M6 task 1, due 11 Jan: closed-loop throughput, 5 runs each, coreshard in both modes on 1,
2 and 4 cores and Redis with io-threads 1 and 4. Each entry is `make bench-cv`'s F1 table, written
by `bench/plot.py --notes` from the run named in its heading. From M6 on, every number comes from
`bench/run_matrix.py` and is kept in `results/raw/<run-id>/`; `docs/BENCHMARKS.md` holds the full
results.

### 2026-12-25, run `20261225-142931-cv-2a07ec5`

| System | Cores | Throughput (req/s, median) | Range | Scaling efficiency | Runs |
| --- | --- | --- | --- | --- | --- |
| coreshard sn | 1 | 529,896 | 526,383 to 534,668 | 1.00 | 5 |
| coreshard sn | 2 | 603,714 | 591,291 to 656,094 | 0.57 | 5 |
| coreshard sn | 4 | 861,971 | 743,407 to 928,568 | 0.41 | 5 |
| coreshard locked | 1 | 504,939 | 499,668 to 517,683 | 1.00 | 5 |
| coreshard locked | 2 | 888,276 | 816,982 to 902,879 | 0.88 | 5 |
| coreshard locked | 4 | 1,252,900 | 1,116,476 to 1,385,597 | 0.62 | 5 |
| Redis 8.12.2, io-threads = cores | 1 | 838,065 | 812,591 to 872,597 | 1.00 | 5 |
| Redis 8.12.2, io-threads = cores | 4 | 894,233 | 783,391 to 902,969 | 0.27 | 5 |

coreshard sn, 4 cores, workload B (the F1 headline): 861,971 requests/s median over 5 runs, coefficient of variation 8.9% (5% or more: too noisy, see the method's caveats).

### 2026-12-25, run `20261225-160955-cv-d36f454`

| System | Cores | Throughput (req/s, median) | Range | Scaling efficiency | Runs |
| --- | --- | --- | --- | --- | --- |
| coreshard sn | 1 | 1,012,802 | 933,295 to 1,094,712 | 1.00 | 5 |
| coreshard sn | 2 | 1,060,368 | 915,785 to 1,204,967 | 0.52 | 5 |
| coreshard sn | 4 | 1,256,588 | 1,024,406 to 1,355,919 | 0.31 | 5 |
| coreshard locked | 1 | 983,398 | 825,209 to 1,070,812 | 1.00 | 5 |
| coreshard locked | 2 | 1,526,486 | 1,283,175 to 1,636,230 | 0.78 | 5 |
| coreshard locked | 4 | 2,071,527 | 1,835,088 to 2,754,750 | 0.53 | 5 |
| Redis 8.12.2, io-threads = cores | 1 | 1,419,114 | 1,267,373 to 1,485,055 | 1.00 | 5 |
| Redis 8.12.2, io-threads = cores | 4 | 1,431,421 | 1,101,366 to 1,481,329 | 0.25 | 5 |

coreshard sn, 4 cores, workload B (the F1 headline): 1,256,588 requests/s median over 5 runs, coefficient of variation 11.8% (5% or more: too noisy, see the method's caveats).

### 2026-12-25, run `20261225-201515-cv-64dd989`

| System | Cores | Throughput (req/s, median) | Range | Scaling efficiency | Runs |
| --- | --- | --- | --- | --- | --- |
| coreshard sn | 1 | 598,397 | 595,991 to 602,098 | 1.00 | 5 |
| coreshard sn | 2 | 662,344 | 655,840 to 667,368 | 0.55 | 5 |
| coreshard sn | 4 | 789,993 | 764,265 to 808,543 | 0.33 | 5 |
| coreshard locked | 1 | 569,178 | 561,965 to 581,319 | 1.00 | 5 |
| coreshard locked | 2 | 1,042,126 | 822,986 to 1,060,697 | 0.92 | 5 |
| coreshard locked | 4 | 1,436,451 | 1,379,398 to 1,473,773 | 0.63 | 5 |
| Redis 8.12.2, io-threads = cores | 1 | 778,593 | 775,523 to 798,672 | 1.00 | 5 |
| Redis 8.12.2, io-threads = cores | 4 | 805,226 | 801,706 to 810,203 | 0.26 | 5 |

coreshard sn, 4 cores, workload B (the F1 headline): 789,993 requests/s median over 5 runs, coefficient of variation 2.1% (under 5%: repeatable).

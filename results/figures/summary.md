# Benchmark summary

## run

Run `20261227-093557-all-6313f32` (profile `all`, commit `6313f32`): 245 repetitions, 0 invalid after retries. Versions: coreshard-server 0.0.1 (RelWithDebInfo, GNU 13.3.0); memtier_benchmark v=2.6.2 sha=00000000:0 bits=64 libevent=2.1.12-stable openssl=OpenSSL 3.0.13 30 Jan 2024 prometheus=yes; Redis server v=8.12.2 sha=00000000:1 malloc=jemalloc-5.3.0 bits=64 build=45cb64290a692cbf; Python 3.12.3, PyYAML 6.0.3.

## F1

![F1](./F1_throughput_vs_cores.png)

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

## F2

![F2](./F2_latency_vs_load.png)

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

## F3

![F3](./F3_throughput_vs_zipf.png)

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

## F4

![F4](./F4_growth_latency.png)

| Table | p50 | p99 | p99.9 | max |
| --- | --- | --- | --- | --- |
| Dict | 649 ns | 5.92 µs | 40.5 µs | 1.67 ms |
| std::unordered_map | 498 ns | 1.95 µs | 3.29 µs | 1.01 s |
| absl::flat_hash_map | 279 ns | 630 ns | 915 ns | 1.17 s |

## F5

![F5](./F5_memory_per_key.png)

| Server and measure | Bytes per key |
| --- | --- |
| coreshard (RSS) | 206 |
| Redis 8.12.2 (RSS) | 147 |
| Redis 8.12.2 (used_memory) | 146 |

## hop

| System | Cores | GET (req/s) | MGET of 10 (req/s) | MGET keys/s | MGET keys/s ÷ GET keys/s |
| --- | --- | --- | --- | --- | --- |
| coreshard sn | 4 | 819,640 | 123,549 | 1,235,494 | 1.51 |
| coreshard locked | 4 | 1,515,383 | 79,583 | 795,831 | 0.53 |
| Redis 8.12.2, io-threads = cores | 4 | 813,748 | 233,998 | 2,339,975 | 2.88 |

## validation

| Tool | Clock starts at | p50 at the same low load (median) | Range over runs | Runs |
| --- | --- | --- | --- | --- |
| memtier, --rate-limiting | its send | 175 µs | 159 µs to 223 µs | 5 |
| coreshard-loadgen, open loop | its send | 150 µs | 148 µs to 150 µs | 5 |
| coreshard-loadgen, open loop | the intended send (F2's clock) | 182 µs | 179 µs to 183 µs | 5 |

At 1,000 requests/s, both timed from the send, the medians are more than 10% apart: coreshard-loadgen's p50 is 14.6% below memtier's. memtier's own runs ranged from 159 µs to 223 µs, coreshard-loadgen's from 148 µs to 150 µs. F2's clock starts at the intended send instead, so it also counts coreshard-loadgen's own send lag (p50 27.1 µs here).

## headline

coreshard sn, 4 cores, workload B (the F1 headline): 791,546 requests/s median over 5 runs, coefficient of variation 1.9% (under 5%: repeatable).

## F6

![F6](./F6_flame.svg)

Run `20261228-084934-profile-27af504`: coreshard-sn.c4.B.uniform.memtier.p16.t8x32, 728,543 requests/s while perf sampled every server thread at 999 Hz for 30 s (104.3 s of CPU time). Each box is a function, as wide as its share of the CPU time, above the function that called it; kernel functions end in `_[k]`. The analysis is in [OPTIMISATIONS.md](../../docs/OPTIMISATIONS.md).

## profile

Profile `20261228-084934-profile-27af504`: coreshard-sn.c4.B.uniform.memtier.p16.t8x32.
While perf recorded: 728,543 requests/s; 104.3 s of server CPU time in 30 s, 3.48 CPUs, or 4.77 µs per request; the busiest server threads 96% / 91% / 88% / 83% busy.

| Where the time went | CPU time (s) | Share |
| --- | ---: | ---: |
| syscall sendto | 27.6 | 26.5% |
| hash table and expiry | 17.1 | 16.4% |
| malloc / free | 12.7 | 12.2% |
| connections and event loop | 10.6 | 10.2% |
| messages (rings, outbox) | 9.9 | 9.5% |
| syscall recvfrom | 5.2 | 5.0% |
| RESP writer | 4.7 | 4.5% |
| syscall write (eventfd) | 3.1 | 3.0% |
| RESP parser | 2.9 | 2.8% |
| syscall epoll_wait | 2.8 | 2.7% |
| commands | 2.1 | 2.0% |
| memcpy / memmove | 2.1 | 2.0% |

| coreshard function (with what it calls) | Share |
| --- | ---: |
| `std::thread::_State_impl` | 100.0% |
| `coreshard::server::EventLoop::run` | 100.0% |
| `coreshard::server::EventLoop::run_once` | 99.6% |
| `coreshard::server::EventLoop::serve` | 54.8% |
| `coreshard::server::ShardDispatcher::end_iteration` | 35.8% |
| `coreshard::server::Connection::flush` | 27.6% |
| `coreshard::server::Connection::on_events` | 27.1% |
| `coreshard::server::Connection::read_and_execute` | 26.9% |
| `coreshard::server::ShardDispatcher::handle` | 24.3% |
| `coreshard::server::EventLoop::send_delivered` | 23.4% |
| `coreshard::cmd::run` | 22.0% |
| `coreshard::server::Connection::execute_complete_commands` | 20.4% |

| Leaf function (self time) | Share |
| --- | ---: |
| `coreshard::store::Dict::lookup` | 15.5% |
| `_raw_spin_unlock_irqrestore [kernel]` | 10.5% |
| `coreshard::server::ShardDispatcher::handle` | 6.8% |
| `_int_malloc` | 4.5% |
| `coreshard::resp::write_bulk` | 4.5% |
| `_raw_spin_unlock_irq [kernel]` | 3.9% |
| `malloc` | 2.6% |
| `coreshard::resp::Parser::parse_array` | 2.3% |
| `_int_free` | 2.2% |
| `coreshard::server::Connection::release_ready_slots` | 2.1% |
| `cfree@GLIBC_2.2.5` | 1.9% |
| `__memmove_avx_unaligned_erms` | 1.9% |

Under strace: 976,682 requests at 48,818 requests/s, 0.392 system calls per request.

| System call | Calls | Failed | Per request |
| --- | ---: | ---: | ---: |
| `recvfrom` | 195,448 | 97,740 | 0.200 |
| `sendto` | 100,169 | 0 | 0.103 |
| `write` | 53,850 | 0 | 0.055 |
| `epoll_wait` | 18,139 | 0 | 0.019 |
| `read` | 15,228 | 0 | 0.016 |
| `accept4` | 46 | 14 | 0.000 |
| `epoll_ctl` | 32 | 0 | 0.000 |
| `setsockopt` | 32 | 0 | 0.000 |
| `close` | 32 | 0 | 0.000 |
| `mprotect` | 11 | 0 | 0.000 |

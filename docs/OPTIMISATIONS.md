# Optimisations

Where coreshard's CPU time goes under the headline load, what was tried because of it, and what
came of it (spec M7). The rules come from the spec: profile first, try one change at a time,
and keep a change only if it beats the run-to-run spread by more than 5%. In short: four changes
were measured, none beat the spread, and v1.0 ships without them.

## How the profile is taken

`make profile` (about 3 minutes) runs `bench/profiling.py` on F1's headline configuration:
coreshard `sn` on 4 cores (vCPUs 2–5), workload B (95% GET, 5% SET) over 1M keys of 64 bytes,
and memtier on vCPUs 6–13 with 8 threads × 4 connections at pipeline depth 16. The server
command, the CPUs, the preload and the client are those of `make bench-all`. After a 10 s
warm-up:

1. **Where the CPU time goes:** `perf record -F 999 -e cpu-clock -g -p <pid> -- sleep 30`
   samples every server thread while memtier runs (spec M7 task 1). FlameGraph's
   `stackcollapse-perf.pl` folds the stacks, and `bench/plot.py` draws them as F6
   ([BENCHMARKS.md](BENCHMARKS.md#f6-where-the-time-goes)) and writes the tables below.
2. **System calls per request:** `strace -c -f -p <pid>` stays attached for a whole 20 s memtier
   run (spec M7 task 2); its count of each call, over memtier's count of requests, gives calls
   per request. strace stops the server at every call, so throughput falls far below the
   headline's while it is attached, and more requests pile up between two calls than they
   would without it: the counts per request are likely lower than in an untraced run. Measured
   the same way before and after a change, they still compare like with like.

perf and strace run on vCPUs 0–1, away from the server and the client. Sampling kernel
functions needs `kernel.perf_event_paranoid` at most 1 and `kernel.kptr_restrict` 0, and strace
needs `kernel.yama.ptrace_scope` 0 where the kernel has Yama; `bench/profiling.py` stops and
prints the `sysctl` line if one is off (the settings reset when WSL restarts). Each profile run
keeps its raw data in `results/raw/<run-id>/`: `perf.folded.gz`, `strace.txt`, `profile.json`
and the exact command lines. `perf.data` itself stays in `build/profile/`, too big for git.

**Reading the tables.** "Where the time went" puts each sample in exactly one place: the
outermost system call it was inside, with everything the kernel did for that call (on
loopback, sending a reply includes the receiving side's TCP processing); else the kernel
outside a system call; else the first part of coreshard that matches, from the innermost
function outwards, so allocating and copying count as themselves wherever they were called
from. "coreshard function" counts a sample once for every coreshard function on its stack, so a
caller includes its callees and the shares add up to more than 100%. "Leaf function" is where
the CPU actually was.

## The profile

<!-- generated:profile -->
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
<!-- /generated:profile -->

## What was tried

The first profile, run `20261228-084934-profile-27af504`, and the spec's list of candidates
picked four changes. Each was built as an option of coreshard-server, off by default, so that
one binary measured the code with and without it; the baseline of each comparison was that
binary with every option off.

| Change | How it was turned on | What it went after, in that profile |
| --- | --- | --- |
| Wake-up suppression | `--suppress-wakeups` (sn) | Writing and reading eventfds: 3.2% of the CPU time and 18% of the system calls |
| Stop at a short read | `--stop-at-short-read` | The `recvfrom` that ends each read with EAGAIN: half of all `recvfrom` calls, a quarter of all system calls |
| mimalloc | `LD_PRELOAD=libmimalloc.so.2` | `malloc` and `free`: 12.2% of the CPU time |
| Prefetching forwarded keys | `--prefetch` (sn) | `Dict::lookup`, the top leaf function: 15.5% |

Two of the spec's suggestions had nothing to work on here. One send per connection per
iteration already held: a connection's replies go out together once the iteration's reading is
done, and the profile shows the read path's own sends at about 0.2% of the time; under strace,
one `sendto` carried 9.75 requests. Bigger receive buffers wouldn't have changed anything
either: each `recv` may take 64 KiB, far more than the requests waiting when it runs.

**Wake-up suppression.** A shard writes another shard's eventfd after pushing messages to it, so
that a sleeping shard wakes up. A shard that is awake doesn't need this: with the option, it
looked in its rings on every loop iteration, and the others wrote its eventfd only once it had
said that it was about to sleep. The danger is a message that arrives between "nothing to do"
and `epoll_wait`, from a producer that still saw the shard awake. A Dekker-style handshake
closed that gap: the shard set its `sleeping` flag, then looked in its rings; a producer pushed,
then read the flag. All four were seq_cst operations, so they fall in one order that respects
each thread's program order, and at least one side sees the other: the shard finds the message
and doesn't sleep, or the producer sees the flag and writes the eventfd. The producer's side was
a seq_cst read-modify-write of the ring's tail rather than a fence, because GCC 13 rejects
`std::atomic_thread_fence` under TSan. Its stress test, `WakeSuppression.NoWakeUpIsLostUnderStress`,
sent bursts from 3 producers to a shard that slept between them thousands of times and counted
the polls that timed out with a message waiting: none, in every build tried (release, debug,
ASan and TSan). Its positive control, a shard that sleeps without saying so, lost some.

**Stop at a short read.** A connection reads its socket until `recv` says EAGAIN, and under load
that last `recv` usually finds nothing. With the option, a `recv` that returned less than it
asked for ended the reading: the socket's receive queue was empty when it ran, and
level-triggered epoll reports the socket again if more has arrived since.

**mimalloc.** Every forwarded request is allocated by one shard and freed by another: the origin
allocates the Request and copies its arguments, the owner frees them and allocates the Response,
which the origin frees. mimalloc returns a block freed by another thread to the heap of the
thread that allocated it, which seemed to suit this pattern; preloaded with `LD_PRELOAD`
(Ubuntu's package `libmimalloc2.0`), it replaces `malloc` and `free` without a rebuild. The
harness checked that each server had really mapped the library, since the dynamic linker only
warns about a preload it can't find.

**Prefetching forwarded keys.** With 1M keys, 64-byte values and 88-byte entries, the keyspace is
far larger than the CPU's caches, so a lookup of a random key likely waits for memory most of its
time. With the option, a request forwarded to another shard carried its key's hash, and the
owner drained its rings 8 messages at a time: before the first of them ran, it asked for every
request's bucket, then for every bucket's first entry, so that the batch waited for memory about
once rather than once per request. Only forwarded requests can be batched this way, about 3 in 4
at 4 shards with uniform keys: a connection's own commands run as they are parsed.

### The measurements

`make bench-opt` (about 75 minutes) measured coreshard sn and the four changes, 5 runs of each in one
shuffled session, so that drift over the session spread over all of them. Throughput came from
memtier at pipeline depth 16, the headline configuration of F1; p99 from coreshard-loadgen at
70% of coreshard sn's peak at depth 1, the same offered load for every change. The table below
is `bench/optimisations.py results/raw/20261228-100758-opt-f4125ee`, from that run's raw data.

**The rule for keeping a change**, written down before the run (spec M7: "keep a change only if
it beats the run-to-run spread by more than 5%"): its throughput or its p99 is better by more
than 5%, as the table rounds it, and each of its 5 runs beats each of coreshard sn's, so the
gain is larger than the spread of either; and neither number is worse by the same test.

<!-- generated:optimisations -->
Run `20261228-100758-opt-f4125ee`, 5 runs of each, in one shuffled session. Throughput: memtier, pipeline depth 16, the headline configuration. p99: coreshard-loadgen at 64,318 requests/s, 70% of coreshard sn's peak at depth 1 (91,884 requests/s), for every row. Medians, with the lowest and highest run. coreshard sn's runs spread over 4.4% of their median in throughput and 27.2% in p99.

| Change | Throughput (req/s) | Δ | p99 (µs) | Δ | Server CPU per request | Kept? |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| none: coreshard sn as it is | 777,287 (756,837–791,348) |  | 2,077 (1,895–2,460) |  | 4.67 µs | baseline |
| wake-up suppression | 798,810 (733,322–838,066) | +2.8% | 1,883 (1,772–946,864) | −9.3% | 4.55 µs | no: within the spread |
| stop at a short read | 761,793 (757,165–801,326) | −2.0% | 1,910 (1,775–312,214) | −8.0% | 4.65 µs | no: within the spread |
| mimalloc (LD_PRELOAD) | 748,498 (746,485–760,590) | −3.7% | 2,025 (1,913–2,331) | −2.5% | 4.87 µs | no: within the spread |
| prefetching forwarded keys | 812,352 (771,445–816,080) | +4.5% | 1,909 (1,822–2,922) | −8.1% | 4.40 µs | no: within the spread |
<!-- /generated:optimisations -->

### What was kept

Nothing. Prefetching came closest: its median throughput was 4.5% higher and each request took
4.40 µs of server CPU against 4.67, but its runs overlapped coreshard sn's. mimalloc made the
server slower, by 3.7%, and each request costlier, at 4.87 µs. Wake-up suppression and stopping
at a short read lowered the median p99 by 9.3% and 8.0%, but one run of each stalled, with a p99
of 946,864 µs and 312,214 µs; the rule counts every valid run, and no run was dropped after
the fact. The stalls' cause was not looked into, as neither change was kept.

So the four changes were removed, and v1.0's server is M6's code: F1–F6 describe it as
published. They stay in git under the tag `m7-candidates`: the code as it was measured, with
the run's data; there, `make bench-opt` measures them again and their tests run as before.

What this says about the hotspots: the largest share, `sendto` at 26.5%, is the kernel's
loopback TCP path, which includes delivering each reply to the client's socket. Replies already
go out once per connection per iteration, and sending less often would mean holding replies
back: latency traded for throughput. Neither attack on the user-space hotspots, the hash
table's lookups (prefetching) and the allocator (mimalloc), gained more than 5%.

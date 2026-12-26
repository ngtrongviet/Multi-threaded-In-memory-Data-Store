# coreshard: design notes

Kept up to date as the project grows, ten minutes per milestone. The spec says what to build;
this file records what was built, why, and what was learned along the way.

| Milestone | State |
| --- | --- |
| M0: repo, toolchain, CI | done, tag `m0` |
| M1: single-threaded RESP server | done, tag `m1` |
| M2: differential testing against Redis | done, tag `m2` |
| M3: multi-threaded server, striped locks | done, tag `m3` |
| M4: shared-nothing message passing | done, tag `m4` |
| M5: custom hash table, incremental rehash and expiry | done, tag `m5` |
| M6: load generator and benchmark suite | done, tag `m6` |
| M7: profiling, optimisation, docs, v1.0 | next |

## Code layout

- All logic lives in one static library, `coreshard_core`. `coreshard-server`, `coreshard_tests`
  and, later, the fuzzers, benchmarks and `coreshard-loadgen` are thin executables linked
  against it, so every component can be unit-tested.
- Namespaces mirror directories (`coreshard::server`, `coreshard::resp`, `coreshard::cmd`,
  `coreshard::store`, `coreshard::msg`), and includes are written from `src/`
  (`#include "server/options.h"`).
- Third-party code enters only through `cmake/deps.cmake`, and no public header of
  `coreshard_core` exposes a third-party type (CLI11 is a private dependency).
- Commands will register through explicit calls, never through self-registering static
  objects: the linker drops any member of `libcoreshard_core.a` that nothing references,
  constructors included.

## Builds

| Preset | Compiler | Optimisation and instrumentation | Used for |
| --- | --- | --- | --- |
| `debug` | GCC 13 | `-g` | development |
| `release` | GCC 13 | `-O2 -g -DNDEBUG -fno-omit-frame-pointer` | benchmarks (the only build of `bench/micro`), profiling |
| `asan` | Clang 18 | `-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all` | memory errors, UB |
| `tsan` | Clang 18 | `-O1 -g -fsanitize=thread` | data races |
| `fuzz` | Clang 18 | `-O1 -g -fsanitize=fuzzer-no-link,address` | libFuzzer targets (from M1) |

- Our own code compiles with `-Wall -Wextra -Wpedantic` as errors; dependencies are exempt.
  Sanitizer flags apply to dependencies too, because TSan needs every translation unit
  instrumented.
- `cmake --workflow --preset <name>` configures, builds and tests in one command, locally and
  in CI.
- `coreshard-server --version` names the build type, compiler and sanitizer, so a benchmark
  can't silently run the wrong binary.
- Dependencies are pinned by commit hash, with the release tag as a comment: a tag can be
  moved, a hash can't. The versions are listed in `results/ENVIRONMENT.md`.

## Quality gates

- CI runs on every pull request and every push to `main`, on `ubuntu-24.04` with the same
  Ubuntu packages as the development machine: GCC 13 release, Clang 18 asan (plus clang-format
  and clang-tidy), Clang 18 tsan, and a 60 s libFuzzer smoke run of the RESP parser. The release
  and asan jobs also run the integration tests against the server they built.
- Sanitizer canaries (`tests/unit/sanitizer_canary_test.cpp`) are planted bugs that run only
  when armed. CI arms them and fails unless each sanitizer catches its bug, so a green sanitizer
  job proves the sanitizer was really on.
- clang-tidy (`bugprone-*`, `concurrency-*`, `performance-*`) treats every finding as an error,
  and CI fails if it checked zero files.

## Profiling

- `perf` is built from the WSL2 kernel source (the tag is in `results/ENVIRONMENT.md`), and flame
  graphs come from `perf script | stackcollapse-perf.pl | flamegraph.pl`. WSL2 exposes no
  hardware counters (`perf stat -e cycles` finds no supported event), so sampling uses the
  `cpu-clock` software event.
- Frame pointers are what make `perf record -g` stacks usable. In the M0 demo program, 0% of
  samples reached `main` without them and 100% with them.
- GCC 13 gives a leaf function that needs no stack frame no frame pointer, even with
  `-mno-omit-leaf-frame-pointer` (Clang 18 keeps one). Frame-pointer stacks then skip that
  leaf's caller: in the demo, 48% of samples showed `main → mix_hashes` with `run` missing.
  DWARF unwinding (`perf record --call-graph dwarf`) restored `main → run → mix_hashes` for 49%,
  at about 75 times the recording size (16.8 MB against 0.22 MB). M7 decides which unwinder the
  hot-path flame graph needs.

## Target architecture (built in M3–M4)

Each core runs one shard thread that owns its connections and one slice of the keys. Work for
a key on another core travels as a message, never through a lock. The `locked` mode keeps the
same front end but shares one striped, mutex-protected table, so the two designs differ only in
how cores share data.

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

## Invariants (written now, tested from M4)

1. **No shared data:** in `sn` mode only shard *i* reads or writes Store *i*, so the data path
   has no locks.
2. **Read-your-writes:** each (source, destination) queue is FIFO, so one connection's commands
   to one shard run in the order sent, and a connection always sees its own writes.
3. **Reply order:** replies leave a connection in request order, whatever order the shards
   answer in.
4. **Closed connections:** a Response for a closed connection is dropped; connection ids are
   never reused.
5. **No blocking:** no thread ever waits for another. A full queue spills into a local overflow
   list, and the shard stops reading from its sockets until that drains, so TCP pushes back on
   the clients.

## Locked mode (M3)

`--mode=locked --threads N` runs N event loops on N threads. Every thread serves every key, from
one table split into 64·N mutex-protected stripes. It is the shared-memory baseline that `sn` mode
must beat in M4.

**Threads and sockets**

- `Server` (`src/server/server.*`) owns N `EventLoop`s and N `std::jthread`s. Each loop has its
  own epoll instance and its own listening socket. All N sockets bind one port with
  `SO_REUSEPORT`, and the kernel spreads new connections over them by a hash of each connection's
  addresses and ports. A connection stays on the thread that accepted it.
- `SO_REUSEPORT` would also let a second server of the same user join the port silently and take
  a share of its clients. `listen_reuseport` therefore binds the port once without it first: if
  anything holds the port, the server fails with M1's "Address already in use".
- SIGINT and SIGTERM are blocked before any thread starts, so every thread inherits the blocked
  mask and a signal waits for the main thread's signalfd, whichever thread the kernel picks. The
  main thread then calls `request_stop()` on each loop (a flag, plus an eventfd write that wakes
  `epoll_wait`) and joins the threads. A loop thread that throws passes its exception to the main
  thread through another eventfd, and the server stops and reports it, rather than hanging or
  calling `std::terminate`.
- `--cpus 0,2,4,6` pins thread *i* to the *i*-th CPU with `pthread_setaffinity_np`.

**Stripes**

- `StripedStore` holds S = 64·N stripes, each `alignas(64) { std::mutex; Store }`, a cache line
  of its own: threads that lock neighbouring stripes don't bounce one line between their cores.
  With far more stripes than threads, two threads rarely want one stripe unless they want one key.
- A key's stripe is `(XXH3(key) >> 32) % S`. The spec says `hash % S`; using the high half keeps
  the low bits independent of the stripe for the bucket index of M5's power-of-two table, and it
  is the expression M4 uses to pick a shard.

**Lock order, and why it can't deadlock**

- `cmd::execute` reads the command's key positions from the command table (M1's `first_key`,
  `last_key`, `key_step`), adds each key's stripe to a `StripedStore::Guard`, sorts and
  deduplicates the stripe numbers, and locks them in ascending order. DBSIZE and FLUSHALL concern
  the whole keyspace and lock every stripe, also in ascending order. Commands without keys lock
  nothing.
- Every thread takes stripes in one global order, so no cycle of threads each waiting for the
  next can form. The deduplication matters as much: `MSET k 1 k 2` names one stripe twice, and
  locking a `std::mutex` a second time from the same thread deadlocks.
- Handlers never see the striped store. Their `Context` holds a `Keyspace&`
  (`src/store/keyspace.h`), and in locked mode that is the guard: every read and write goes
  through it to the right stripe's table, and debug builds assert that the stripe is one the
  command locked. A wrong key position in the command table fails a test instead of becoming a
  data race.
- The guard keeps up to 16 stripe numbers inline and allocates only beyond that.

**Atomicity: locked versus sn**

- In locked mode a command holds all of its stripes from its first read to its last write, so
  every command is atomic. Other clients see all of an MSET or none of it; an MGET sees its keys
  at one instant; a DEL of several keys removes them together; DBSIZE counts and FLUSHALL clears
  with every stripe held.
- In `sn` mode (M4), a command whose keys live on different shards is split into one part per
  shard, and each shard applies its part when its queue reaches it. Each key's update is atomic,
  but the command as a whole is not: a concurrent MGET can see some of an MSET's keys updated and
  others not yet. Redis Cluster refuses such commands with `CROSSSLOT`; coreshard runs them and
  documents the difference.
- `StripedStoreThreads.MsetIsAtomicToMget` and the stress test's MSET groups check the locked
  half of this.

**Costs, for M6 to measure**

- Every command that names a key takes at least one mutex and hashes each key. A hot key
  serialises every thread on its stripe, so Zipf-skewed workloads should hurt locked mode more
  than uniform ones.
- DBSIZE and FLUSHALL take all 64·N mutexes and stall every thread while they hold them. Neither
  is in the benchmark mixes.
- ThreadSanitizer's deadlock detector follows at most 64 mutexes held by one thread, fewer than
  DBSIZE holds from 2 threads up. The stress test therefore runs the TSan server with
  `detect_deadlocks=0`; the unit tests keep the detector (see TESTING.md).

## Shared-nothing mode (M4)

`--mode=sn --threads N` gives each of N shard threads its own slice of the keys. A shard thread
owns its event loop, its listening socket (the same `SO_REUSEPORT` port as the others), its
connections, one Store (a `ShardKeyspace`), an `Outbox`, and an eventfd in the `Mailbox`. All
that threads share is the command table, read-only after startup, and the mailbox's
N × (N − 1) single-producer, single-consumer rings. A key belongs to shard
`(XXH3(key) >> 32) % N`, the bits locked mode uses for stripes.

**Message flow.** A command for a key another shard owns travels there as a `Request` (the
connection's id, a reply slot, a part number, the command, copies of its arguments) and comes back
as a `Response` holding the reply already in RESP form. A command whose keys live on several
shards is split, one part per shard, and the parts' replies are gathered in the connection's
reply slot:

```mermaid
sequenceDiagram
    participant C as Client
    participant S0 as Shard 0 (owns the connection)
    participant S1 as Shard 1
    participant S2 as Shard 2
    C->>S0: MGET k1 k2 k3
    Note over S0: k1 on shard 0, k2 on shard 1, k3 on shard 2
    S0->>S0: open reply slot 7 (3 parts), run MGET k1 here
    S0->>S1: Request(conn, slot 7, part 1, MGET k2)
    S0->>S2: Request(conn, slot 7, part 2, MGET k3)
    S1-->>S0: Response(slot 7, part 1, "*1 $2 v2")
    S2-->>S0: Response(slot 7, part 2, "*1 $-1")
    Note over S0: slot 7 complete: values put back in key order
    S0->>C: *3 reply, after the replies to commands before it
```

**Routing** reads the command table only (`src/cmd/router.*`). A single-key command goes whole
to the key's owner. A multi-key command splits into units of `key_step` arguments (MSET's key
with its value); if all units land on one shard, the whole command goes there, otherwise each
involved shard gets its units in argument order and the table's `gather` field says how to
combine the replies: in key order (MGET), summed (DEL, EXISTS, DBSIZE), or `+OK` once every part
acknowledged (MSET, FLUSHALL). DBSIZE and FLUSHALL go to every shard. Commands without keys
(PING, QUIT, INFO...) and every error about the command itself (unknown name, wrong argument
count, MSET with an unpaired key) are answered where the connection lives. The part that belongs
to the connection's own shard runs at once, without a message.

**One loop iteration:** wait for events (polling, after a yield, while messages are waiting);
accept, read, parse and run local commands, turning remote ones into Requests; drain the rings
if the eventfd fired: run each Request on the local store and queue its Response, put each
Response into its connection's slot; push this iteration's messages, overflow first, and write
each destination's eventfd once; send the replies that completed; pause or resume reading
(back-pressure).

**How each invariant holds** (see [Invariants](#invariants-written-now-tested-from-m4)):

1. *No shared data.* Every store access goes through `ShardKeyspace`, and debug builds assert on
   each one that the calling thread owns the shard and the shard owns the key. Requests carry
   copies of their arguments, never pointers into the sender's buffers, and Responses carry
   bytes. TSan watches every suite.
2. *Read-your-writes.* A ring is FIFO and only one thread pushes to it. When a ring is full,
   later messages for that destination queue behind the waiting ones in the outbox, even if the
   ring has room again by then. A connection's commands for its own shard run at once, in order;
   for any other shard they all take the same ring. So one connection's commands for one key run
   in the order sent.
3. *Reply order.* Each connection keeps a deque of reply slots. A reply known at once goes
   straight to the output only while no slot is pending; otherwise it becomes a ready slot of its
   own. Only ready slots at the head of the deque leave.
4. *Closed connections.* A Response names its connection by id, and ids count up per shard and
   are never reused, so a late Response is dropped rather than reaching a newer connection. A
   client that shuts down its sending side still gets the replies owed to it; one that resets
   is closed at once and its pending slots are dropped.
5. *No blocking.* `try_push` never waits. What doesn't fit waits in the destination's overflow
   list and is retried every iteration; while one list holds more than 10,000 messages, the shard
   stops reading its sockets, so the kernel's buffers fill and TCP slows the clients down.

**Why MSET isn't atomic in sn mode.** Each shard applies its part of an MSET when the part
reaches it: the connection's own shard at once, the others when their rings deliver. In between,
another client's MGET over the same shards can see some keys new and others old;
`tests/stress/counters.py` counts such reads (none in locked mode, a large share in sn mode).
Making it atomic would need locks held across shards (two-phase locking) or a coordinator's
extra round trip, which is exactly the cost sn mode exists to avoid; Redis Cluster refuses such
commands with `CROSSSLOT` instead. Each key's own update stays atomic, a connection always sees
its own writes (invariant 2), and multi-key DEL and EXISTS, and DBSIZE, are likewise sums of
moments that differ slightly from shard to shard.

**Costs and choices**

- A remote command costs a Request and a Response on the heap, copies of its arguments, two
  ring transfers and, batched per iteration, the eventfd writes. With uniform keys, 1 − 1/N of
  single-key commands are remote: 75% at 4 shards. M6 measures what a hop costs.
- A shard with messages waiting for room polls instead of sleeping, since nothing wakes it when
  a ring drains. It yields the CPU before each poll: free when it has a core to itself, and
  decisive when threads outnumber cores. Without the yield, a back-pressure test on a 2-CPU
  machine took 7.5 s instead of 0.07 s, because the spinning shards kept the one that had to
  drain the ring off the CPU.
- Ring slots hold `std::unique_ptr`s (inside a `std::variant` of Request and Response): moving
  one costs a pointer, like the spec's "released into the ring", and a ring or overflow list
  destroyed with messages still inside frees them, which LeakSanitizer checks at shutdown.
- The ring capacity is a runtime option (`--queue-capacity`, default 4,096) rather than the
  spec's "build with queue capacity 8": the same back-pressure test, without a second build.
- At most 64 shards: there are N × (N − 1) rings, 4,032 of them at 64.
- `--mode` still defaults to `locked`, so nothing that ran before changed behaviour.

## Storage: Dict and expiry (M5)

Both modes now keep keys in `Dict` (`src/store/dict.*`), a chained hash table built like
Redis's, instead of `std::unordered_map`, and expire them actively from a min-heap of deadlines
(`src/store/expiry.*`). `Store` puts the two together; locked mode has one per stripe, sn mode
one per shard. Command handlers saw none of this change: they still go through `Keyspace`.

**The table.** Each key is an `Entry {hash, key, value, expire_at_ms, ttl_version, next}`,
allocated on its own and chained from its bucket. The bucket is the hash's low bits; shards and
stripes use the high bits, so the two choices stay independent. Keeping the 64-bit hash means
moving an entry never hashes its key again, and a lookup compares hashes before bytes.

**Growing without stopping.** When the entries reach the bucket count (load factor 1), `Dict`
allocates a second bucket array twice the size and starts moving buckets into it, one per
insert, find or erase, plus as many as fit in 1 ms whenever the event loop is idle. Until the
move is over, lookups try the old array, then the new one, and new keys go into the new one; when
the old array is empty, it's freed and the arrays swap. No operation pays for the whole move. A
std::unordered_map relinks every node inside the one insert that crosses its load factor, a
pause that grows with the table (the growth benchmark below measures it); here each operation
moves one bucket, about one entry.

- Entries never move: a move relinks them. An `Entry*` a command holds stays valid until its
  key is erased, however much the table grows meanwhile.
- The bucket arrays come from `calloc`, not `new[]()`. glibc maps large blocks fresh from the
  kernel, whose pages are already zero, so allocating 16M buckets (128 MiB) writes nothing; each
  page costs a fault on first touch, spread over the rehash. `new[]()` would write all 128 MiB
  inside one insert, tens of milliseconds, the very stall the design exists to avoid.
- What's left of the pause is freeing the old array when a rehash ends: `munmap` hands a 64 MiB
  array's 16,384 pages back to the kernel in one call, a few milliseconds. M7 could return the
  array piece by piece (`madvise`) as the move passes it; the spec leaves optimisation to M7.
- The table never shrinks: the spec's API (`find`, `insert_or_assign`, `erase`, `size`,
  `clear`, `rehashing()`) has no shrink, and only FLUSHALL gives the memory back.

**Chaining against open addressing.** `absl::flat_hash_map` stores entries inline in one array
and probes it, so a lookup touches fewer cache lines and an insert allocates nothing; chaining
pays an allocation per key and a pointer hop per lookup. But an open-addressing table must move
every entry into its new array at once. The growth benchmark puts numbers on both sides: insert
and find throughput, and p50, p99, p99.9 and max latency per insert while each table grows to
10M keys (`bench/micro/dict_bench.cpp`, recorded in `results/notes.md`). Each table hashes with
XXH3 there, so the comparison is of the tables alone.

**Expiry.** Lazy expiry stays (an access finds an expired key and deletes it); active expiry now
reclaims keys that nothing reads. Every key with an expiry time has a `{expire_at_ms, key,
ttl_version}` item in the min-heap. A TTL change doesn't look for the old item, which would cost
O(n): it pushes a new one and gives the entry a new version, so the old item goes stale. A popped
item counts only if its key still exists with the same version (lazy invalidation).

- Versions come from one counter per `Dict`, not one per entry. A per-entry counter restarts
  when a key is deleted and set again, so the new key could match a stale item of the old one
  and expire at the old time. A unit test plants exactly that case.
- Each key with an expiry time has exactly one current item, so the heap's stale items are
  `size − keys_with_expiry`. When they're more than half, the heap is rebuilt from the current
  ones: the heap stays below twice the keys with an expiry time, however often TTLs change.
  Each rebuild removes at least as many items as it keeps, so it costs O(1) per TTL change on
  average, but all at once: unlike the rehash, it isn't spread out.
- An `Entry`'s expiry time has no public setter. Commands change it through
  `Keyspace::set_expiry()`, so no TTL change can miss the heap.

**Timers in the event loop** (spec §3, step 6). After each iteration's replies have gone out, the
dispatcher runs active expiry (until the earliest deadline is still to come, or 1 ms) and, if
the iteration had nothing else to do, the rehash (1 ms). Then it tells the loop how long it may
sleep: not at all while work is left, otherwise until the next deadline is 1 ms past (a key is
alive at its expiry time), and never more than 100 ms. In sn mode a shard with no deadlines
sleeps until something happens, since only its own thread gives its keys expiry times. In locked
mode every thread can give any stripe a deadline, so each thread looks after a share of the
stripes (every N-th), locks one at a time, runs a round at most once per millisecond while busy,
and looks again at least every 100 ms, as Redis's active expiry does (hz 10). A thread nobody
connects to must still run its share: the loop's first iteration runs the timers rather than
sleeping until an event (bug 2 in `docs/TESTING.md`).

## Load generator and benchmark suite (M6)

The benchmarks get a tool of their own for latency, and a harness that turns one command into
every figure. `docs/BENCHMARKS.md` describes the method; this section, the design choices.

**Why a load generator of our own.** memtier, the standard tool, measures throughput well but is
closed loop: each connection sends its next request when the last reply arrives, so a server
stall slows the sender down, and the requests that would have queued behind the stall are never
sent, so their latency is never measured (coordinated omission). `coreshard-loadgen`
(`tools/loadgen`) sends on a schedule instead. memtier stays for throughput, where closed loop is
the right model, and checks the new tool at low load, where the two must agree.

- **Threads and connections:** T threads, each with its own epoll instance and C connections,
  share nothing while running, like the server's loops. Each records into its own HdrHistogram,
  without locks or atomics on the hot path; the histograms are merged once, at the end, and a test
  checks that merging loses nothing.
- **The schedule:** each connection's send times are a Poisson process at R / (T × C), fixed by
  the run's seed alone (`derive_seed` gives every connection its own stream). The times never
  depend on replies; that is what makes the load open loop.
- **Latency from the intended time:** a request goes out at its scheduled time, or as soon as its
  connection's pipeline has room, and its latency runs from the scheduled time. Time spent waiting
  for a full pipeline is the server's doing, so latency includes it. Each request is also timed
  from its actual send, the clock memtier uses, for one purpose: the low-load cross-check with
  memtier. That clock leaves out the send lag and any wait for room in the pipeline, so it hides
  queueing as a closed loop does, and it is never reported as latency.
- **Send lag measures the tool, not the server:** actual minus intended send time, counted from
  when the pipeline last got room. Sleeping in `epoll_pwait2` with a nanosecond timeout and 1 ns
  of timer slack (Linux adds 50 µs by default) keeps it to tens of microseconds; a run with a p99
  over 1 ms is invalid, as is one where a thread runs above 90% CPU.
- **Nothing is lost at the window's edges:** requests due during the warm-up are sent but not
  measured; after the measured window, requests already due in it are still sent and waited for,
  up to `--drain` seconds. Any left then are counted as unfinished, which invalidates the run:
  an overloaded server shows up as invalid, not as a quietly lower latency.
- **Deterministic randomness:** keys, commands and send times come from xoshiro256** with
  conversions written out, because the standard library's distributions differ between
  implementations. Zipf ranks use YCSB's generator, whose two most frequent ranks are exact and
  whose rank 1 the unit tests check against theory.
- **Replies:** a RESP2 scanner of its own (`tools/loadgen/reply.cpp`) only finds where each reply
  ends and whether it is an error, and shares no code with the server's parser under test.

**The harness.** `bench/matrix.yaml` lists groups of points (system, cores, tool, workload, key
distribution, pipeline depth), one group per figure or table, and profiles that pick groups.
`bench/run_matrix.py` runs a profile; a point asked for by two groups runs once.

- Every repetition starts the system fresh, pinned with `taskset`, preloads the keys and checks
  `DBSIZE`, so no run inherits another's memory state.
- The repetitions run in an order shuffled with the matrix's seed, so drift over the hours of a
  run spreads across systems instead of favouring the one measured first.
- Validity is checked per repetition and a failed one is retried, up to three attempts; the raw
  output of every attempt is kept.
- `bench/plot.py` reads only each repetition's `result.json`, which `run_matrix.py` writes in one
  format for both tools. It draws the figures and writes the tables into `docs/BENCHMARKS.md`, so
  the text and the figures can't disagree.

## Still to write

- M1: the RESP parser model, the connection and event loop, the command table.
- M2: the differential test and what it found.

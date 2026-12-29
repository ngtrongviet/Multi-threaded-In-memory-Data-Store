# coreshard: design notes

What was built, why, and what was learned along the way, milestone by milestone. The spec says
what to build; this file records the decisions behind the code. How each layer is tested is in
[TESTING.md](TESTING.md), how fast it all is in [BENCHMARKS.md](BENCHMARKS.md), and what the
profile showed and what was tried because of it in [OPTIMISATIONS.md](OPTIMISATIONS.md).

| Milestone | What it added | Tag |
| --- | --- | --- |
| M0 | Repository, toolchain, build presets, CI | `m0` |
| M1 | The single-threaded RESP2 server: parser, connection, event loop, command table | `m1` |
| M2 | The differential test against Redis | `m2` |
| M3 | `locked` mode: N event loops over one striped table | `m3` |
| M4 | `sn` mode: shards, messages between them, ordered reply slots | `m4` |
| M5 | Dict with incremental rehashing, active expiry | `m5` |
| M6 | The open-loop load generator, the benchmark matrix and its figures | `m6` |
| M7 | The profile, four candidate optimisations (none kept), the docs; release v1.0 | `m7`, `v1.0` |

## Components

| Component | Owns | Does | Files |
| --- | --- | --- | --- |
| Server | the N event loops and their threads, the stop signals | Starts and pins the threads; on SIGINT or SIGTERM stops and joins them | `src/server/server.*`, `main.cpp`, `options.*` |
| Event loop (one per thread) | an epoll instance, a listening socket, its connections, an eventfd | Accepts, reads, runs commands, sends replies; runs the timers | `src/server/loop.*` |
| Dispatcher | — | Where a command runs: the striped store (`locked`) or the key's shard (`sn`); the only code that differs between the modes | `src/server/dispatch.h`, `shard.*` |
| Connection | its socket, input and output buffers, parser state, reply slots | Splits pipelined input into commands; sends replies in request order | `src/server/conn.*`, `src/util/buffer.h` |
| RESP parser and writer | — | Bytes into commands; replies straight into the output buffer | `src/resp/*` |
| Command table | — | Name → handler, arity, flags and key positions, which locking and routing read | `src/cmd/table.*`; handlers in `strings.cpp`, `keys.cpp`, `admin.cpp` |
| Router (`sn`) | — | A key's shard, `(XXH3(key) >> 32) % N`; splits multi-key commands by shard | `src/cmd/router.*` |
| Mailbox and outbox (`sn`) | N × (N − 1) SPSC rings, one eventfd per shard; per-destination overflow lists | Move Requests and Responses between threads without locks or waiting | `src/msg/*` |
| Store | a Dict and an expiry heap | The data; lazy and active expiry; incremental rehashing | `src/store/store.*`, `dict.*`, `expiry.*` |
| StripedStore (`locked`) | 64·N stripes of {mutex, Store} | The shared table that `sn` mode is compared with | `src/store/striped_store.*` |

Command handlers see neither mode: they reach the data through `Keyspace`
(`src/store/keyspace.h`), which a single Store, locked mode's guard and sn mode's shard keyspace
each implement.

## Code layout

- All logic lives in one static library, `coreshard_core`. `coreshard-server`, `coreshard_tests`,
  the fuzzer, the micro-benchmarks and `coreshard-loadgen` are thin executables linked against
  it, so every component can be unit-tested.
- Namespaces mirror directories (`coreshard::server`, `coreshard::resp`, `coreshard::cmd`,
  `coreshard::store`, `coreshard::msg`), and includes are written from `src/`
  (`#include "server/options.h"`).
- Third-party code enters only through `cmake/deps.cmake`, and no public header of
  `coreshard_core` exposes a third-party type (CLI11 is a private dependency).
- Commands register through explicit calls, never through self-registering static objects:
  the linker drops any member of `libcoreshard_core.a` that nothing references, constructors
  included.

## Builds

| Preset | Compiler | Optimisation and instrumentation | Used for |
| --- | --- | --- | --- |
| `debug` | GCC 13 | `-g` | development |
| `release` | GCC 13 | `-O2 -g -DNDEBUG -fno-omit-frame-pointer` | benchmarks (the only build of `bench/micro`), profiling |
| `asan` | Clang 18 | `-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all` | memory errors, UB |
| `tsan` | Clang 18 | `-O1 -g -fsanitize=thread` | data races |
| `fuzz` | Clang 18 | `-O1 -g -fsanitize=fuzzer-no-link,address` | the RESP parser's libFuzzer target |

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
  and asan jobs also run the integration tests against the server they built, and the
  differential test against Redis 8.12.2 runs in its own workflow.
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
  at about 75 times the recording size (16.8 MB against 0.22 MB).
- M7's profile kept frame pointers, which are cheap to record for four threads over 30 s. What a
  GCC leaf's missing caller costs is small: the leaf itself, where the CPU was, is always
  recorded, so OPTIMISATIONS.md's leaf-function table is exact; only its areas and its inclusive
  "coreshard function" table can miss that one caller.

## Architecture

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

## The five invariants

Written down before M4's code, and each tested from then on (see
[How each invariant holds](#shared-nothing-mode-m4) and TESTING.md).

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

## One thread, one port (M1)

M1's server is a single thread with one epoll loop. Every later mode keeps its parts: M3 runs N
copies of the loop, and M4 changes only where a command runs.

**Parsing.** `resp::Parser` takes one connection's input and returns one command at a time.
Clients send arrays of bulk strings (`*<n>\r\n`, then `$<len>\r\n<bytes>\r\n` for each);
anything else is an inline command, a line of words as typed into telnet. A command may arrive
over many reads, and the parser remembers how much of it is already checked, so a command costs
the same work however finely it is split. Its arguments are `string_view`s into the input
buffer, not copies: the connection runs each command before it reads again, so they stay valid,
and a warm parser allocates nothing. Limits bound what one client can make the server hold:
1,048,576 arguments, 64 MiB per bulk string, 64 KiB per inline line, and 1 GiB for one unfinished
command (the parser limits each argument, the connection their total). Bytes that break the
protocol get an `ERR Protocol error` reply, and then the connection closes, as in Redis.

**The connection.** Each connection has an id that is never reused, its parser, and two
`Buffer`s: one heap block each, whose readable bytes are always contiguous, so the parser sees one
span and `recv` and `send` each take one pointer. On a readiness event it reads, runs every
complete command in order, appends each reply to its output, then sends until the socket would
block. Pipelining needs nothing more: one read can hold many commands, and their replies leave
together. Each event reads at most 1 MiB, so that one client streaming at full speed can't keep
the loop from everyone else; level-triggered epoll reports the rest on the next iteration. A
client that stops reading its replies is closed once 64 MiB of them are waiting. Replies are
encoded straight into the output buffer (`resp::Writer`), with no allocation per reply, and every
socket gets `TCP_NODELAY`, so that Nagle's algorithm can't hold a small reply back.

**The event loop.** One thread, one level-triggered epoll instance, one listening socket and the
connections it accepted. Each iteration waits for events and handles them all, then runs the
timers (from M5: active expiry and the idle rehash), which say how long the next wait may last.
A connection is watched for EPOLLOUT only while replies wait to be sent, so an idle one costs no
wake-ups. A loop that runs out of file descriptors stops watching its listening socket until a
connection closes: the waiting client stays in the backlog, so level-triggered epoll would
report the socket again at once, forever. The server listens on 127.0.0.1 only, as it has no
authentication.

**The command table.** Each command is a `CommandSpec`: its name, its arity (exactly n arguments,
or at least n), its flags (write, read-only, admin, multi-key) and its key positions (first,
last, step), as in Redis's own table. Names match in any letter case. Handlers are plain
functions that append exactly one reply, keep no state, and reach the data only through
`Keyspace`. The key positions are what the later milestones build on: M3 locks the stripes of
exactly those keys and M4 routes by them, so a handler never knows which mode it runs in. The
table checks each entry as it is added (a multi-key flag without a range of keys throws, for
example), and the unit tests build the full table, so a wrong entry fails a test before it can
reach a server.

## The differential test (M2)

Real Redis is the oracle: `tests/diff` sends the same seeded random streams of commands to Redis
and to coreshard and compares every reply. Three choices keep the comparison strict and its
results reproducible:

- **Deterministic replies only.** Every TTL it sets is at least 1000 s, so nothing expires during
  a run, and the comparison relaxes exactly three things: errors compare by their first word,
  TTL and PTTL may differ by 1 s, and INFO is never compared. Options outside the spec are never
  sent, since Redis would accept them and coreshard deliberately doesn't.
- **Concurrent streams that can't interfere.** In concurrent mode each of 16 connections has its
  own key prefix, so its replies don't depend on how the streams interleave, and DBSIZE and
  FLUSHALL are left out.
- **Mismatches minimised automatically.** A failing stream is cut down (halves, quarters, … single
  commands, each cut kept while the mismatch reproduces on a fresh keyspace) and saved under
  `tests/diff/repros/`, and the integration suite replays every saved repro from then on.

A build with a planted bug (INCR adds 2) proves the harness in CI: the difftest must catch it
and minimise it to at most three commands. The client in `tests/diff` is a raw-socket
RESP reader of its own, independent of the server's parser under test. TESTING.md has the
details and the log of bugs found.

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

**How each invariant holds** (see [The five invariants](#the-five-invariants)):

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

**The rings and memory ordering.** Each ring has one producer and one consumer, so two
counters and acquire/release ordering are enough; no compare-and-swap, no lock. The producer
writes a slot, then publishes it with a release store of `tail`; the consumer's acquire load of
`tail` makes the slot's contents visible before it reads them. Popping is the mirror image: a
release store of `head` hands the slot back, and the producer's acquire load of `head` keeps it
from overwriting a slot the consumer is still reading. With relaxed ordering instead, nothing
would stop the consumer from seeing the new `tail` before the slot's contents. Each counter sits
on a cache line of its own, written by one thread only, next to that thread's cached copy of the
other counter: a thread reads the other's line only when its copy says full or empty, so in
steady state neither line moves between cores.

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
  array's 16,384 pages back to the kernel in one call, a few milliseconds. Returning the array
  piece by piece (`madvise`) as the move passes it would spread that out too; M7's profile, of a
  table that had stopped growing, gave no reason to try it.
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

## Profiling and optimisation (M7)

M7 profiled F1's headline configuration (`sn`, 4 cores, workload B) under memtier and counted
its system calls with strace, then tried four changes one at a time, each against the rule that
a change stays only if it beats the run-to-run spread by more than 5%. The largest shares of the
CPU time were the kernel's `sendto` path (26.5%, most of it loopback TCP), the hash table (16.4%)
and `malloc` and `free` (12.2%). Prefetching forwarded keys came closest (4.5% more
throughput, within the spread); mimalloc made the server slower; suppressing wake-ups and
stopping at a short read lowered the median p99 but each had a run that stalled. None was kept,
so v1.0's server is M6's code, and the candidates stay at the tag `m7-candidates` with the run's
data. [OPTIMISATIONS.md](OPTIMISATIONS.md) has the profile, the method and the table.

## Trade-offs against Redis, Redis Cluster and Dragonfly

| | Redis 8, I/O threads | Redis Cluster | Dragonfly | coreshard `sn` | coreshard `locked` |
| --- | --- | --- | --- | --- | --- |
| Who executes commands | One main thread; I/O threads read, parse and write | One main thread per node; each node holds some of the 16,384 hash slots | One thread per core, each owning a shard | One thread per core, each owning a shard | Every thread, on a shared striped table |
| A key on another core or node | Not possible: one data thread | The client is redirected (`MOVED`) and talks to the owner | A message to the owner's thread; a connection's fiber waits for it | A message to the owner's thread; the connection's reply slot waits for it | No hop: the stripe's mutex |
| Multi-key command across owners | Atomic | Refused (`CROSSSLOT`) unless every key is in one slot | Atomic, through a transaction framework built on the VLL lock manager | Runs, but not atomic as a whole | Atomic: all its stripes held |
| Scales with cores by | I/O threads only | More nodes, and cluster-aware clients | Shards | Shards | Threads, while stripes don't contend |

- **Against Redis:** Redis gets atomicity of everything (and `MULTI`, Lua) for free from its one
  data thread, and pays for it once that thread is busy: in F1 it stays flat (773k, 755k and 796k
  requests/s at 1, 2 and 4 cores). coreshard spreads the data over cores, so it can grow past one
  thread, but has to pay either in locks (`locked`) or in hops (`sn`).
- **Against Redis Cluster:** the cluster avoids hops by making clients route each key to its
  owner, which is what F1's N × Redis measures on one machine: with no coordination it beats
  `sn` at 2 and 4 cores, but clients must know the topology, and a multi-key command must stay
  within one hash slot.
  coreshard `sn` takes any command on any connection and pays the hop in the server instead; for
  multi-key commands it trades the cluster's refusal for non-atomic execution.
- **Against Dragonfly:** coreshard `sn` has Dragonfly's shape, shard-per-core with messages
  between threads, without two of its main parts. Dragonfly runs each connection in a fiber, so
  a command that needs other shards can wait in straight-line code, and it makes multi-key
  commands atomic across shards with VLL; it also does its I/O through io_uring and keeps keys in
  its Dashtable, a segmented table that grows one segment at a time. coreshard keeps one event
  loop per thread with explicit reply slots instead of fibers, executes cross-shard commands non-
  atomically, uses epoll, and grows a Redis-style chained table incrementally. Those
  differences are also where `sn` would go next (README, "What I would do next").

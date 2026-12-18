# coreshard: design notes

Kept up to date as the project grows, ten minutes per milestone. The spec says what to build;
this file records what was built, why, and what was learned along the way.

| Milestone | State |
| --- | --- |
| M0: repo, toolchain, CI | done, tag `m0` |
| M1: single-threaded RESP server | done, tag `m1` |
| M2: differential testing against Redis | next |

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
| `release` | GCC 13 | `-O2 -g -DNDEBUG -fno-omit-frame-pointer` | benchmarks, profiling |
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

## Still to write

- M1: the RESP parser model, the connection and event loop, the command table.
- M2: the differential test and what it found.
- M3: the striped store and lock ordering.
- M4: message flow, scatter-gather, and why `MSET` is not atomic across shards in `sn` mode.
- M5: the hash table's incremental rehash and the expiry heap.

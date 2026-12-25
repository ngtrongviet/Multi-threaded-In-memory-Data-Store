# coreshard

[![CI](https://github.com/ngtrongviet/Multi-threaded-In-memory-Data-Store/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/ngtrongviet/Multi-threaded-In-memory-Data-Store/actions/workflows/ci.yml)

A Redis-compatible in-memory key-value server written in C++20. It runs one event loop per CPU
core, and each core owns one shard of the keyspace (shared-nothing), which is where the name
comes from. A striped-lock mode is kept in the same codebase, so the two designs are compared by
measurement rather than argued. coreshard speaks RESP2, so `redis-cli`, `redis-py` and
`memtier_benchmark` work against it unchanged.

> **Status:** M6 is done: `coreshard-loadgen`, an open-loop load generator that corrects for
> coordinated omission, and a benchmark suite that rebuilds every figure from one command
> (`make bench-all`); `docs/BENCHMARKS.md` sets out the method, and that command fills in its
> results. Keys live in a custom hash table that grows a bucket at a time. `--mode=sn` gives each
> of N threads its own shard of the keys; `--mode=locked` (the default) shares one striped table.
> Next: M7, profiling, optimisation and v1.0.

## Quickstart

Needs Ubuntu 24.04 (native or WSL2) with GCC 13, Clang 18, CMake 3.28+ and Ninja; the install
step in [`.github/workflows/ci.yml`](.github/workflows/ci.yml) lists the exact packages.

```bash
cmake --workflow --preset release    # configure, build and run the unit tests
./build/release/coreshard-server --version
cmake --workflow --preset asan       # the same under AddressSanitizer + UBSan (also: tsan)
```

Run the server, then connect from a second terminal:

```bash
./build/release/coreshard-server    # 127.0.0.1:7379 (--port to change); Ctrl-C stops it
./build/release/coreshard-server --threads 4    # M3: 4 event-loop threads, one striped table
./build/release/coreshard-server --mode=sn --threads 4    # M4: 4 shards, no shared keys
redis-cli -p 7379
```

Commands: `GET SET MGET MSET INCR DECR INCRBY DECRBY APPEND STRLEN` (`SET` takes `EX`, `PX`, `NX`
and `XX`), `DEL EXISTS EXPIRE PEXPIRE TTL PTTL PERSIST DBSIZE FLUSHALL` and `PING ECHO QUIT
SELECT 0`, plus the `COMMAND`, `CONFIG GET`, `CLIENT SETNAME`/`SETINFO` and `INFO` stubs that
clients send when they connect.

## Testing

| Layer | What runs | In CI |
| --- | --- | --- |
| Unit | GoogleTest, one suite per component | every preset |
| Integration | pytest + redis-py against a real server process, one per test | release and asan |
| Fuzz | libFuzzer + ASan on the RESP parser | 60 s per run |

```bash
cmake --workflow --preset asan          # unit tests; also debug, release, tsan
python3 -m venv .venv && .venv/bin/pip install -r tests/integration/requirements.txt
.venv/bin/pytest tests/integration      # against build/release/coreshard-server
CORESHARD_SERVER=build/asan/coreshard-server .venv/bin/pytest tests/integration
cmake --workflow --preset fuzz && mkdir -p /tmp/fuzz-new
./build/fuzz/fuzz/resp_parser_fuzz /tmp/fuzz-new fuzz/corpus -max_total_time=600
```

Under ASan, a leak or a memory error in the server fails the integration test that started it.
The fuzzer writes new inputs to `/tmp/fuzz-new`, so the committed corpus only seeds the run.

## Non-goals

- **Other data types:** lists, hashes, sets, sorted sets.
- **Server features:** Lua, `MULTI`/`EXEC`, pub/sub, replication, clustering, TLS,
  AUTH/ACL, RESP3, `SCAN`/`KEYS`.
- **Multi-key atomicity across shards in `sn` mode:** each key's update is atomic, but an
  `MSET` or `DEL` spanning shards is not atomic as a whole. Redis Cluster refuses such
  commands with a `CROSSSLOT` error; coreshard runs them non-atomically and documents it.
- **Production hardening:** config files, daemonising, memory-fragmentation tuning.

## Future work

Planned, but cut to protect the schedule; none of these is in v1.0:

- io_uring instead of epoll
- Eviction under a memory limit
- AOF persistence
- Valkey and Dragonfly as benchmark baselines (Redis 8 remains the baseline)
- A Zipf skew sweep beyond θ = 0.99, and a 1 KiB value-size variant of the benchmarks

## License

MIT. See [LICENSE](LICENSE).

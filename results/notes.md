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

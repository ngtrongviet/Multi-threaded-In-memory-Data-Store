# Optimisations

Where coreshard's CPU time goes under the headline load, and what was changed because of it
(spec M7). The rules come from the spec: profile first, try one change at a time, and keep a
change only if it beats the run-to-run spread by more than 5%.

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
No profile yet: `make profile` records one, and `bench/plot.py` writes it here.
<!-- /generated:profile -->

## What was tried

Measured after the profile, one change at a time.

# Environment

Every test and benchmark result in this repository was produced on the machine described
below. Sections are pasted from raw command output, never retyped. When any version
changes, update this file in the same commit as the results it affects.

## Windows-side settings

- Power plan: _(fill in: High Performance)_
- `%UserProfile%\.wslconfig`: see the captured block below

## Benchmark conditions

How the laptop was set up for the published benchmark runs (`docs/BENCHMARKS.md`, Hardware):

- On the charger, browsers and other programs closed, the laptop left alone for the whole run.
- Processor boost off on mains power, from a Windows terminal:
  `powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR PERFBOOSTMODE 0`, then
  `powercfg /setactive SCHEME_CURRENT`; the earlier value goes back the same way afterwards.
  With boost on, the same configurations ran 1.44 to 1.82 times faster but far less repeatably
  (headline CV 11.8% in run `20261225-160955-cv-d36f454`, against 2.1% with boost off in run
  `20261225-201515-cv-64dd989`).
- Windows Update paused before a long run: the first full run was stopped overnight by a
  restart, probably an update, and finished with `run_matrix.py --resume`.

## Captured system and toolchain
Captured on 2026-12-03.

```text
$ Windows: CPU, cores, logical processors, physical RAM
Name                      : Intel(R) Core(TM) Ultra 5 225H
NumberOfCores             : 14
NumberOfLogicalProcessors : 14
RAM GiB: 14.9

$ wsl.exe --version
WSL version: 3.0.5.0
Kernel version: 6.18.58.1-1
WSLg version: 1.0.79
MSRDC version: 1.2.7391
Direct3D version: 1.611.1-81528511
DXCore version: 10.0.26100.1-240331-1435.ge-release
Windows version: 10.0.26200.6901

$ .wslconfig

$ nproc && free -h
14
               total        used        free      shared  buff/cache   available
Mem:           7.2Gi       1.2Gi       5.9Gi       4.1Mi       308Mi       6.0Gi

$ lscpu (summary)
CPU(s):                                  14
Model name:                              Intel(R) Core(TM) Ultra 5 225H
Thread(s) per core:                      1
Core(s) per socket:                      14
Socket(s):                               1

$ lsb_release -ds && uname -r
Ubuntu 24.04.5 LTS
6.18.58.1-microsoft-standard-WSL2

$ compilers and build tools
g++-13 (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
Ubuntu clang version 18.1.3 (1ubuntu1)
cmake version 3.28.3
ninja 1.11.1
Python 3.12.3
git version 2.43.0
```
]633;E;echo;d62fb4f7-6393-4ee8-bae1-fc33e69ee626]633;C
## Dependencies (pinned in cmake/deps.cmake, recorded 2026-12-06)

```text
GIT_REPOSITORY https://github.com/google/googletest.git
GIT_TAG        063de7e9578f82b369302001269680b4b1553359  # v1.18.0
GIT_REPOSITORY https://github.com/google/benchmark.git
GIT_TAG        a6b4a9f00b36c19af9997d68a1cf6e0b5b3d032c  # v1.10.0
GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
GIT_TAG        c87183a77d67f7d37e3d2d1b7eaac5e7c695e4f0  # v0.8.4
GIT_REPOSITORY https://github.com/HdrHistogram/HdrHistogram_c.git
GIT_TAG        30e9ce6ef5dcdc60f9270e1ca03c0966eaaf71d0  # 0.12.1
GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
GIT_TAG        cbd58a3696887b34c70949aef21a71735a0c2ad5  # v2.7.2
```

## Benchmark, profiling and test tools (recorded 2026-12-10)

```text
Redis server v=8.12.2 sha=00000000:1 malloc=jemalloc-5.3.0 bits=64 build=45cb64290a692cbf
memtier_benchmark v=2.6.2 sha=00000000:0 bits=64 libevent=2.1.12-stable openssl=OpenSSL 3.0.13 30 Jan 2024 prometheus=yes
apt: redis-server 6:8.12.2-1rl1~noble1, memtier-benchmark 2.6.2~noble; held: memtier-benchmark redis redis-server redis-tools
perf version 6.18.58.1.ga989171929be
perf source: microsoft/WSL2-Linux-Kernel tag linux-msft-wsl-6.18.58.1 (commit a989171929be); perf_event_paranoid=1
FlameGraph: 41fee1f99f9276008b7cd112fca19dc3ea84ac32
Python 3.12.3
ulimit -n: 65536
```

Python packages (top level; requirements.txt pins every package):

```text
matplotlib==3.11.2
pandas==3.1.2
pytest==9.2.0
pytest-timeout==2.4.0
PyYAML==6.0.4
redis==8.2.0
```

CPU topology for thread pinning (`lscpu -e`):

```text
CPU NODE SOCKET CORE L1d:L1i:L2:L3 ONLINE
  0    0      0    0 0:0:0:0          yes
  1    0      0    1 1:1:1:0          yes
  2    0      0    2 2:2:2:0          yes
  3    0      0    3 3:3:3:0          yes
  4    0      0    4 4:4:4:0          yes
  5    0      0    5 5:5:5:0          yes
  6    0      0    6 6:6:6:0          yes
  7    0      0    7 7:7:7:0          yes
  8    0      0    8 8:8:8:0          yes
  9    0      0    9 9:9:9:0          yes
 10    0      0   10 10:10:10:0       yes
 11    0      0   11 11:11:11:0       yes
 12    0      0   12 12:12:12:0       yes
 13    0      0   13 13:13:13:0       yes
```

## Benchmark tools (M6)

Recorded on 2026-12-25. Every benchmark run also stores these in its `run.json`.

```text
memtier_benchmark v=2.6.2 sha=00000000:0 bits=64 libevent=2.1.12-stable openssl=OpenSSL 3.0.13 30 Jan 2024 prometheus=yes
Redis server v=8.12.2 sha=00000000:1 malloc=jemalloc-5.3.0 bits=64 build=45cb64290a692cbf
Python 3.12.3
matplotlib      3.11.2
PyYAML          6.0.3
```

# Environment

Every test and benchmark result in this repository was produced on the machine described
below. Sections are pasted from raw command output, never retyped. When any version
changes, update this file in the same commit as the results it affects.

## Windows-side settings

- Power plan: _(fill in: High Performance)_
- `%UserProfile%\.wslconfig`: see the captured block below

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
]633;E;echo;d62fb4f7-6393-4ee8-bae1-fc33e69ee626]633;C
## Dependencies (pinned in cmake/deps.cmake, recorded 2026-12-08)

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

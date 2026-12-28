# Thin wrappers (spec §6 Repository structure): the commands below are the documented ones in
# docs/BENCHMARKS.md and docs/TESTING.md; nothing here does more than call them.
#
#   make build                 the release build: server, load generator, micro-benchmarks
#   make test                  configure, build and run the unit tests (release preset)
#   make bench-quick           a 2-minute sanity check against bench/quick_baseline.json
#   make bench-quick-baseline  the same, saving its numbers as the new baseline
#   make bench-cv              the CV numbers (spec M6 task 1), about 50 minutes
#   make bench-validate        coreshard-loadgen against memtier at low load, about 15 minutes
#   make bench-all             every figure and table from scratch, about 5.5 hours
#   make figures               the figures and tables again, from the newest full run
#   make profile               F6, the flame graph, and system calls per request, about 3 minutes
#   make release-check         spec §7's checks before a release (stress, SIGTERM under load, the
#                              1M-command difftest, 10 minutes of fuzzing), about 20 minutes

# The repository's virtual environment when there is one (spec §9 step 5), else python3.
PYTHON ?= $(if $(wildcard .venv/bin/python3),.venv/bin/python3,python3)

.PHONY: build test bench-quick bench-quick-baseline bench-cv bench-validate bench-all figures \
	profile release-check

build:
	cmake --preset release
	cmake --build --preset release

test:
	cmake --workflow --preset release

bench-quick: build
	$(PYTHON) bench/run_matrix.py --profile quick

bench-quick-baseline: build
	$(PYTHON) bench/run_matrix.py --profile quick --save-baseline

bench-cv: build
	$(PYTHON) bench/run_matrix.py --profile cv
	$(PYTHON) bench/plot.py --latest cv --out build/bench-cv --no-docs --notes

bench-validate: build
	$(PYTHON) bench/run_matrix.py --profile validate
	$(PYTHON) bench/plot.py --latest validate --out build/bench-validate --no-docs

bench-all: build
	$(PYTHON) bench/run_matrix.py --profile all
	$(PYTHON) bench/plot.py --latest all

figures:
	$(PYTHON) bench/plot.py --latest all

profile: build
	$(PYTHON) bench/profiling.py
	$(PYTHON) bench/plot.py --latest all

release-check: build
	$(PYTHON) tests/release/release_check.py

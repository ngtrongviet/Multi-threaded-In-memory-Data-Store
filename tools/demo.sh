#!/usr/bin/env bash
# The README's demo: coreshard with 4 shards, a cross-shard MGET from redis-cli, then
# make bench-quick. It types each command, runs it and pauses, so that a recording of it reads
# like a session at the keyboard. Needs the release build, redis-cli, memtier_benchmark and a free
# port 7379. Watch it live with `bash tools/demo.sh`. docs/demo.cast was recorded with
# asciinema 2.x and docs/demo.gif made from it with agg:
#   asciinema rec --cols 100 --rows 30 -i 3 -c "bash tools/demo.sh" docs/demo.cast
#   agg docs/demo.cast docs/demo.gif
# The -i 3 cuts every pause longer than 3 s to 3 s, which shortens bench-quick's 2 minutes.
set -euo pipefail
cd "$(dirname "$0")/.."

type_out() {  # shows a command as if typed at a prompt
  local text=$1 i
  printf '\033[1;32m$\033[0m '
  for ((i = 0; i < ${#text}; i++)); do
    printf '%s' "${text:i:1}"
    sleep 0.04
  done
  printf '\n'
}

run() {  # types a command, runs it, leaves time to read what it printed
  type_out "$*"
  "$@"
  sleep 2.5
}

note() {
  printf '\033[36m# %s\033[0m\n' "$1"
  sleep 2.5
}

note "coreshard in shared-nothing mode: 4 threads, each owning one shard of the keys"
type_out "./build/release/coreshard-server --mode=sn --threads 4 &"
./build/release/coreshard-server --mode=sn --threads 4 &
server=$!
sleep 1.5
run redis-cli -p 7379 PING
run redis-cli -p 7379 MSET user:1 alice user:2 bob user:3 carol
note "user:1, user:2 and user:3 belong to shards 1, 3 and 2: one MGET, three shards"
run redis-cli -p 7379 MGET user:1 user:2 user:3 nobody
run redis-cli -p 7379 INCR visits
run redis-cli -p 7379 SET session abc EX 60
run redis-cli -p 7379 TTL session
type_out "kill -TERM $server"
kill -TERM "$server"
wait "$server"
sleep 1.5
note "make bench-quick: 2 minutes of measuring, its pauses cut to 3 s in this recording"
type_out "make bench-quick"
status=0
make bench-quick || status=$?
sleep 1
note "the bench-quick lines are the result: this build against bench/quick_baseline.json"
sleep 3
exit "$status"

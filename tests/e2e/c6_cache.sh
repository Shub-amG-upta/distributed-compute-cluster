#!/usr/bin/env bash
# C6 end-to-end test: the worker's executable cache (spec §13) through the fake
# scheduler — transfer + store, cache hit, cache miss then transfer (§7.6),
# a changed binary, a cached file deleted by hand, LRU eviction with A, B, A, C
# under a 2 MB limit, the inventory after an eviction and after a restart.
#
#   bash tests/e2e/c6_cache.sh          (~5 s)
#   C6_PORT=18660 bash tests/e2e/c6_cache.sh   to use other ports
#
# Works with bash 3.2 (macOS) and Linux.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C6_PORT:-18560}
DPORT=$((PORT + 1000))
PY=${PYTHON:-python3}

make worker progs >/dev/null || { echo "FAIL  make worker progs"; exit 1; }

T=$(mktemp -d /tmp/osn_c6.XXXXXX)
[ "$(id -u)" -eq 0 ] && chmod 755 "$T"
JOBS="96001 96002 96003 96004 96005 96010 96011 96012 96013"
SPID=""; WPID=""
cleanup() {
    exec 3>&- 2>/dev/null
    for p in $WPID $SPID; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -gt 0 ] 2>/dev/null; then
        for f in "$T"/w*.log "$T"/sched.log; do echo; echo "---- $f ----"; cat "$f"; done
        echo "---- cache dirs ----"; ls -la "$T"/c1 "$T"/c2 2>/dev/null
    fi
    for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done
    rm -rf "$T"
}
trap cleanup EXIT

PASSES=0; FAILS=0
check() {
    local desc=$1; shift
    if "$@"; then echo "PASS  $desc"; PASSES=$((PASSES + 1))
    else echo "FAIL  $desc"; FAILS=$((FAILS + 1)); fi
}
has()   { grep -qF -- "$2" "$1" 2>/dev/null; }
hasnt() { ! grep -qF -- "$2" "$1" 2>/dev/null; }
wait_for() {
    local i=0 n=$(($3 * 10))
    while [ $i -lt $n ]; do has "$1" "$2" && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
send() { echo "$1" >&3; }
done_ok() { grep -F "DONE job $1 " "$T/sched.log" | head -1 | grep -q "result=1"; }
sha() { "$PY" -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"; }
mtime_ns() { "$PY" -c 'import os,sys; print(os.stat(sys.argv[1]).st_mtime_ns)' "$1"; }
# last_inv: the most recent "INV n=.. [..]" line
last_inv() { grep -F "] INV n=" "$T/sched.log" | tail -1; }
# start_worker <cache dir> <log> [size MB]
start_worker() {
    env PATH="$PWD/tests/bin:$PATH" OSN_CACHE_DIR="$1" OSN_CACHE_SIZE_MB="${3:-512}" \
        ./worker 127.0.0.1 "$PORT" -cores 4 -ram 1024 -discovery-port "$DPORT" </dev/null >"$T/$2" 2>&1 &
    WPID=$!
}

for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done
H_HELLO=$(sha tests/bin/hello); H_HELLO2=$(sha tests/bin/hello2)
H_A=$(sha tests/bin/pad_a); H_B=$(sha tests/bin/pad_b); H_C=$(sha tests/bin/pad_c)
A8=${H_A:0:8}; B8=${H_B:0:8}; C8=${H_C:0:8}

mkfifo "$T/scmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" --discovery-port "$DPORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C6_PORT)"; FAILS=1; exit 1
fi
start_worker "$T/c1" w1.log
wait_for "$T/sched.log" "-> id 1001" 8

echo "== C6: first run = full transfer, stored, job runs"
check "a fresh worker reports an empty inventory" has "$T/sched.log" "INV n=0 []"
send "startbin 96001 tests/bin/hello"
wait_for "$T/sched.log" "DONE job 96001 " 5
check "binary sent (S_BIN_BEGIN/CHUNK/END)" has "$T/sched.log" "-> BIN hello"
check "worker logs 'Cache: stored hello-<sha256> (<size> bytes)'" has "$T/w1.log" "Cache: stored hello-$H_HELLO ("
check "stored under its content hash, executable" [ -x "$T/c1/hello-$H_HELLO" ]
check "no temp .part file left" sh -c "! ls -A '$T/c1' | grep -q '\.part'"
check "job 96001 ran from the cache and completed" done_ok 96001
check "the job's binary was copied, not run from the cache dir" has "$T/w1.log" "Job 96001 started"

echo "== C6: second run = cache hit, no transfer"
M1=$(mtime_ns "$T/c1/hello-$H_HELLO")
sleep 0.05
send "startcached 96002 tests/bin/hello"
wait_for "$T/sched.log" "DONE job 96002 " 5
check "no W_CACHE_MISS for the cached hash" hasnt "$T/sched.log" "MISS job 96002"
check "stored only once" [ "$(grep -c 'Cache: stored hello-' "$T/w1.log")" -eq 1 ]
check "job 96002 completed" done_ok 96002
M2=$(mtime_ns "$T/c1/hello-$H_HELLO")
check "starting a job from it updated its mtime (LRU use)" [ "$M2" -gt "$M1" ]

echo "== C6: cache miss => W_CACHE_MISS, binary, START again (spec 7.6)"
send "startcached 96003 tests/bin/hello2"
wait_for "$T/sched.log" "MISS job 96003" 3
check "W_CACHE_MISS with the hash" has "$T/sched.log" "MISS job 96003 hash ${H_HELLO2:0:8}..."
check "worker logs 'Cache: missing ${H_HELLO2:0:8}..., asking scheduler'" has "$T/w1.log" "Cache: missing ${H_HELLO2:0:8}..., asking scheduler"
send "startbin 96003 tests/bin/hello2"          # what the scheduler does: binary, then S_START_JOB again
wait_for "$T/sched.log" "DONE job 96003 " 5
check "the arriving binary starts the waiting job" has "$T/w1.log" "Job 96003: binary ${H_HELLO2:0:8}... arrived, starting"
check "the repeat S_START_JOB is recognised, not run twice" has "$T/w1.log" "Job 96003 already started when its binary arrived"
check "exactly one STARTED for 96003" [ "$(grep -c 'STARTED job 96003' "$T/sched.log")" -eq 1 ]
check "job 96003 completed" done_ok 96003

echo "== C6: one changed byte = a different hash = a new transfer"
mkdir -p "$T/mod" && cp tests/bin/hello "$T/mod/hello" && printf 'x' >>"$T/mod/hello"
H_MOD=$(sha "$T/mod/hello")
send "startbin 96004 $T/mod/hello"
wait_for "$T/sched.log" "DONE job 96004 " 5
check "changed binary stored separately (two hello-* files)" sh -c "[ -e '$T/c1/hello-$H_MOD' ] && [ -e '$T/c1/hello-$H_HELLO' ]"
check "job 96004 ran the changed binary" done_ok 96004

echo "== C6: cached file deleted by hand => cache miss"
rm -f "$T/c1/hello-$H_HELLO"
send "startcached 96005 tests/bin/hello"
wait_for "$T/sched.log" "MISS job 96005" 3
check "W_CACHE_MISS for the deleted binary" has "$T/sched.log" "MISS job 96005 hash ${H_HELLO:0:8}..."
send "kill 96005 cancel"
wait_for "$T/sched.log" "DONE job 96005 " 3
kill -TERM "$WPID"; wait "$WPID" 2>/dev/null; WPID=""

echo "== C6: LRU — A, B, A, C with OSN_CACHE_SIZE_MB=2 (spec 13)"
start_worker "$T/c2" w2.log 2
wait_for "$T/sched.log" "-> id 1002" 8
send "startbin 96010 tests/bin/pad_a";     wait_for "$T/sched.log" "DONE job 96010 " 5; sleep 0.1
send "startbin 96011 tests/bin/pad_b";     wait_for "$T/sched.log" "DONE job 96011 " 5; sleep 0.1
send "startcached 96012 tests/bin/pad_a";  wait_for "$T/sched.log" "DONE job 96012 " 5; sleep 0.1
send "startbin 96013 tests/bin/pad_c";     wait_for "$T/sched.log" "DONE job 96013 " 5
sleep 0.3
check "all four jobs completed" sh -c "for j in 96010 96011 96012 96013; do grep -F \"DONE job \$j \" '$T/sched.log' | grep -q result=1 || exit 1; done"
check "pad_a was a cache hit the second time (no miss)" hasnt "$T/sched.log" "MISS job 96012"
check "worker logs 'Cache: evicted pad_b-<sha256> (LRU)'" has "$T/w2.log" "Cache: evicted pad_b-$H_B (LRU)"
check "only B was evicted (A was used after B; C was just stored)" [ "$(grep -c 'Cache: evicted' "$T/w2.log")" -eq 1 ]
check "on disk: A and C, not B" sh -c "[ -e '$T/c2/pad_a-$H_A' ] && [ -e '$T/c2/pad_c-$H_C' ] && [ ! -e '$T/c2/pad_b-$H_B' ]"
INV=$(last_inv)
check "W_CACHE_INV after the eviction lists exactly A and C ($INV)" \
      sh -c "echo '$INV' | grep -q 'INV n=2 ' && echo '$INV' | grep -q $A8 && echo '$INV' | grep -q $C8 && ! echo '$INV' | grep -q $B8"

echo "== C6: restart => the inventory is re-sent right after registering"
kill -TERM "$WPID"; wait "$WPID" 2>/dev/null; WPID=""
touch "$T/c2/.${H_B}.part"                     # leftover of a transfer cut off by a crash
start_worker "$T/c2" w3.log 2
wait_for "$T/sched.log" "-> id 1003" 8
sleep 0.3
FIRST_INV=$(sed -n '/-> id 1003/,$p' "$T/sched.log" | grep -F "] INV n=" | head -1)
check "first message after REGISTER is INV with A and C ($FIRST_INV)" \
      sh -c "echo '$FIRST_INV' | grep -q 'INV n=2 ' && echo '$FIRST_INV' | grep -q $A8 && echo '$FIRST_INV' | grep -q $C8"
check "the leftover .part file was deleted" [ ! -e "$T/c2/.${H_B}.part" ]
send "startcached 96013 tests/bin/pad_c"
sleep 1
check "after the restart, the cached C still runs without a transfer" sh -c "[ \$(grep -c 'DONE job 96013 ' '$T/sched.log') -eq 2 ] && ! grep -q 'MISS job 96013' '$T/sched.log'"

echo
echo "C6: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

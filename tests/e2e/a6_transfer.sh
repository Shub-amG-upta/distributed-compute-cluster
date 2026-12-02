#!/usr/bin/env bash
# A6 end-to-end test: binary and checkpoint transport (spec §13, §14).
#
#   bash tests/e2e/a6_transfer.sh       (~60 s; needs python3)
#
# Part 1-5 use tests/fakes/fake_worker.py (it saves every binary it receives and
# verifies its SHA-256). Part 6 uses the real ./worker and its cache (Track C, C6)
# if it is built. Ports 18086/19096.
set -u
cd "$(dirname "$0")/../.." || exit 1

TCP=18086
UDP=19096
LOG=/tmp/a6_sched.log
FC="python3 tests/fakes/fake_client.py --port $TCP --user kg"
BIG=/tmp/osn_big.bin
FAILS=0
PIDS=()
WORKER=""
NW=0                     # fake workers started so far (worker ids 1001, 1002, ...)

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
skip() { echo "SKIP  $*"; }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
has() { grep -qF -- "$2" "$1"; }

cleanup() {
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

wait_for() {   # wait_for <file> <fixed string> [seconds]
    local f=$1 s=$2 t=${3:-5} i=0
    while [ $i -lt $((t * 10)) ]; do
        grep -qF -- "$s" "$f" 2>/dev/null && return 0
        sleep 0.1; i=$((i + 1))
    done
    return 1
}

line_of() { grep -nF -- "$2" "$1" | head -1 | cut -d: -f1; }   # first line number, or empty
sha8() { python3 -c "import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],'rb').read()).hexdigest()[:8])" "$1"; }
fsize() { python3 -c "import os,sys;print(os.path.getsize(sys.argv[1]))" "$1"; }
count_fds() {
    if [ -d /proc/$1/fd ]; then ls /proc/$1/fd | wc -l; else lsof -p "$1" 2>/dev/null | wc -l; fi
}
job_id_in() { sed -n 's/.*Job ID assigned: \([0-9]*\).*/\1/p' "$1" | tail -1; }

start_scheduler() {   # start_scheduler <log>
    ./scheduler $TCP FIFO -discovery-port $UDP >"$1" 2>&1 &
    SCHED=$!; PIDS+=("$SCHED")
    wait_for "$1" "Listening for incoming connections..." 5
}

# start a new fake worker (the previous one keeps running unless killed first)
new_fake_worker() {
    NW=$((NW + 1))
    python3 tests/fakes/fake_worker.py --port $TCP --cores 4 --ram 4096 "$@" >/tmp/a6_w$NW.log 2>&1 &
    WORKER=$!; PIDS+=("$WORKER")
    WLOG=/tmp/a6_w$NW.log
    WID=$((1000 + NW))
    wait_for "$LOG" "Worker $WID connected" 8
}
stop_worker() { kill "$1" 2>/dev/null; wait "$1" 2>/dev/null; }

echo "== building"
make -s >/dev/null && make -s progs >/dev/null || { echo "FAIL  build"; exit 1; }
pass "build"
HELLO=$(cd tests/bin && pwd)/hello
HELLO2=$(cd tests/bin && pwd)/hello2
head -c 30000000 /dev/urandom >"$BIG"

start_scheduler "$LOG"

# ================================================================ 1. sent / cached / changed byte
new_fake_worker
W1=$WORKER; W1LOG=$WLOG
H=$(sha8 "$HELLO"); N=$(fsize "$HELLO")
$FC --wait 2 "submit $HELLO -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_c1.txt 2>&1
check "worker received and verified hello ($H, $N bytes)" wait_for "$W1LOG" "binary $H OK ($N bytes)" 5
check "scheduler: Job 1: sent ... ($N bytes, sha256 $H...) -> Worker 1001" \
    has "$LOG" "Job 1: sent $HELLO ($N bytes, sha256 $H...) -> Worker 1001"
check "job 1 completed" has /tmp/a6_c1.txt "[Event] Job 1 COMPLETED successfully."
$FC --wait 2 "submit $HELLO -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_c2.txt 2>&1
check "second submit: already cached, not sending" \
    has "$LOG" "Job 2: $HELLO already cached (sha256 $H...) on Worker 1001, not sending"
check "second submit: no second transfer" bash -c "[ \$(grep -cF '<- S_BIN_BEGIN' '$W1LOG') -eq 1 ]"
check "job 2 completed from the cached copy" has /tmp/a6_c2.txt "[Event] Job 2 COMPLETED successfully."
H2=$(sha8 "$HELLO2")
$FC --wait 2 "submit $HELLO2 -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_c3.txt 2>&1
check "one byte different -> new hash ($H2 != $H)" [ "$H2" != "$H" ]
check "hello2 is transferred" wait_for "$LOG" "Job 3: sent $HELLO2 ($N bytes, sha256 $H2...) -> Worker 1001" 3
stop_worker "$W1"

# ================================================================ 2. file changed after submit
printf 'original bytes\n' >/tmp/a6_mut.bin
$FC "submit /tmp/a6_mut.bin -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_c4.txt 2>&1   # no live worker: stays QUEUED
JM=$(job_id_in /tmp/a6_c4.txt)
printf 'CHANGED bytes!\n' >/tmp/a6_mut.bin
new_fake_worker
check "scheduler notices the file changed since submit" \
    wait_for "$LOG" "Job $JM: /tmp/a6_mut.bin changed since submit (hash mismatch); the worker will reject it" 5
check "worker rejects the mismatching bytes" wait_for "$WLOG" "binary MISMATCH" 5
sleep 1.5
$FC "status $JM" >/tmp/a6_c5.txt 2>&1
check "job with an undeliverable binary ends FAILED" has /tmp/a6_c5.txt "Job $JM [FAILED]"
stop_worker "$WORKER"

# ================================================================ 3. 30 MB to a slow worker
new_fake_worker --slow-read --read-chunk 262144
SLOW=$WORKER; SLOWLOG=$WLOG; SLOWID=$WID
HB=$(sha8 "$BIG")
$FC "submit $BIG -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_c6.txt 2>&1
wait_for "$SLOWLOG" "<- S_BIN_BEGIN" 5
python3 - "$TCP" "$SCHED" >/tmp/a6_big.txt 2>&1 <<'EOF'
import socket, sys, time
sys.path.insert(0, "tests/fakes")
import osnwire as ow
port, pid = int(sys.argv[1]), sys.argv[2]
def rss_kb():
    try:
        for line in open("/proc/%s/status" % pid):
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    except OSError:
        return None
s = socket.create_connection(("127.0.0.1", port), timeout=5)
ow.send(s, ow.MSG_C_HELLO, {"username": "probe"}); ow.recv(s)
worst, rss0, rss_max = 0.0, rss_kb(), 0
for _ in range(12):
    t0 = time.monotonic()
    ow.send(s, ow.MSG_C_NODES)
    while True:
        t, m = ow.recv(s)
        if t == ow.MSG_S_REPLY:
            break
    worst = max(worst, (time.monotonic() - t0) * 1000)
    r = rss_kb()
    if r:
        rss_max = max(rss_max, r)
    time.sleep(0.25)
print("nodes_worst_ms=%d" % worst)
print("nodes_fast=%s" % (worst < 200))
if rss0:
    print("rss_growth_kb=%d" % (rss_max - rss0))
    print("memory_bounded=%s" % (rss_max - rss0 < 16 * 1024))   # far below the 30 MB file
else:
    print("memory_bounded=True")
EOF
check "nodes answered < 200 ms during a 30 MB transfer ($(grep worst /tmp/a6_big.txt))" has /tmp/a6_big.txt "nodes_fast=True"
check "scheduler memory stays bounded during the transfer ($(grep growth /tmp/a6_big.txt))" has /tmp/a6_big.txt "memory_bounded=True"
check "30 MB transfer completes and verifies" wait_for "$SLOWLOG" "binary $HB OK (30000000 bytes)" 40
check "scheduler logged the 30 MB send" has "$LOG" "($((30000000)) bytes, sha256 $HB...) -> Worker $SLOWID"
stop_worker "$SLOW"

# ================================================================ 4. order: CKPT_PUT, BIN_*, START_JOB (after a migrate)
new_fake_worker --checkpoint --job-seconds 30
HOLD=$WORKER; HOLDID=$WID
$FC "submit $HELLO -cores 1 -ram 64 -time 60 -prio 1" >/tmp/a6_c7.txt 2>&1
JO=$(job_id_in /tmp/a6_c7.txt)
wait_for "$LOG" "Job $JO checkpoint #1" 5
new_fake_worker
DEST=$WORKER; DESTLOG=$WLOG; DESTID=$WID
$FC --wait 3 "migrate $JO" >/tmp/a6_c8.txt 2>&1
wait_for "$DESTLOG" "<- S_START_JOB job=$JO" 8
a=$(line_of "$DESTLOG" "<- S_CKPT_PUT job=$JO seq=1"); b=$(line_of "$DESTLOG" "<- S_BIN_BEGIN")
c=$(line_of "$DESTLOG" "<- S_BIN_END"); d=$(line_of "$DESTLOG" "<- S_START_JOB job=$JO")
check "migrated job reaches Worker $DESTID with: CKPT_PUT ($a) < BIN_BEGIN ($b) < BIN_END ($c) < START_JOB ($d)" \
    bash -c "[ -n '$a' ] && [ -n '$b' ] && [ -n '$c' ] && [ -n '$d' ] && [ $a -lt $b ] && [ $b -lt $c ] && [ $c -lt $d ]"
check "START_JOB says a checkpoint came first (has_ckpt=1)" bash -c "grep -F '<- S_START_JOB job=$JO' '$DESTLOG' | grep -qF 'has_ckpt=1'"
stop_worker "$HOLD"; stop_worker "$DEST"

# ================================================================ 5. worker dies mid-transfer
sleep 0.5
FD0=$(count_fds "$SCHED")
new_fake_worker --slow-read          # 4 KiB per 50 ms: the 30 MB file will take minutes
VICTIM=$WORKER; VID=$WID
$FC "submit $BIG -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_c9.txt 2>&1
wait_for "$WLOG" "<- S_BIN_BEGIN" 5
sleep 1
kill -9 "$VICTIM"; wait "$VICTIM" 2>/dev/null
check "scheduler logs the close mid-transfer" wait_for "$LOG" "Worker $VID connection closed" 5
sleep 1
check "scheduler still running" kill -0 "$SCHED"
FD1=$(count_fds "$SCHED")
check "no fd leaked (open fds $FD0 before, $FD1 after)" [ "$FD1" -eq "$FD0" ]
$FC nodes >/tmp/a6_c10.txt 2>&1
check "scheduler still answers" has /tmp/a6_c10.txt "--- Cluster Status ---"
kill "$SCHED" 2>/dev/null; wait "$SCHED" 2>/dev/null

# ================================================================ 6. the real worker's cache (C6)
if [ -x ./worker ] && make -s testbin >/dev/null 2>&1; then
    LOG2=/tmp/a6_sched_real.log
    start_scheduler "$LOG2"
    CACHE=/tmp/a6_realcache; rm -rf "$CACHE"
    OSN_CACHE_DIR=$CACHE env PATH=/tmp/osn_testbin:$PATH ./worker 127.0.0.1 $TCP -cores 2 -ram 1024 \
        -discovery-port $UDP >/tmp/a6_real_worker.log 2>&1 &
    RW=$!; PIDS+=("$RW")
    if wait_for "$LOG2" "Worker 1001 connected" 10; then
        $FC --wait 2.5 "submit $HELLO -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_r1.txt 2>&1
        check "real: first submit is sent" has "$LOG2" "Job 1: sent $HELLO ($N bytes, sha256 $H...) -> Worker 1001"
        check "real: worker stored it in its cache" has /tmp/a6_real_worker.log "Cache: stored hello-"
        check "real: job 1 completed" has /tmp/a6_r1.txt "[Event] Job 1 COMPLETED successfully."
        $FC --wait 2.5 "submit $HELLO -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_r2.txt 2>&1
        check "real: second submit already cached" has "$LOG2" "Job 2: $HELLO already cached (sha256 $H...) on Worker 1001, not sending"
        check "real: job 2 completed from the cache" has /tmp/a6_r2.txt "[Event] Job 2 COMPLETED successfully."
        $FC --wait 2.5 "submit $HELLO2 -cores 1 -ram 64 -time 5 -prio 1" "logs 1" >/tmp/a6_r3.txt 2>&1
        check "real: hello2 (one byte different) is sent" has "$LOG2" "Job 3: sent $HELLO2 ($N bytes, sha256 $H2...) -> Worker 1001"
        check "real: the job's output came back" has /tmp/a6_r3.txt "Hello from job"
        rm -f "$CACHE"/hello-*
        $FC --wait 3 "submit $HELLO -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a6_r4.txt 2>&1
        check "real: deleted from cache -> worker reports a miss" has /tmp/a6_real_worker.log "Cache: missing $H"
        check "real: scheduler re-sends after the miss" has "$LOG2" "Job 4: sent $HELLO ($N bytes, sha256 $H...) -> Worker 1001"
        check "real: job 4 still completes" has /tmp/a6_r4.txt "[Event] Job 4 COMPLETED successfully."
    else
        fail "real worker registered"
    fi
else
    skip "real worker cache (./worker not built)"
fi

rm -f "$BIG" /tmp/a6_mut.bin
echo
if [ $FAILS -eq 0 ]; then echo "A6 TRANSFER: ALL PASS"; exit 0; fi
echo "A6 TRANSFER: $FAILS FAILED (scheduler log: $LOG; outputs in /tmp/a6_*)"
exit 1

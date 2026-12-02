#!/usr/bin/env bash
# A7 end-to-end test: -depends-on, -group (spec §8) and -every cron (spec §12).
#
#   bash tests/e2e/a7_deps_cron.sh      (~45 s; needs python3)
#
# Scheduler (Track B's brain after M1, the stub before) + fake workers.
# Ports 18087/19097.
set -u
cd "$(dirname "$0")/../.." || exit 1

TCP=18087
UDP=19097
LOG=/tmp/a7_sched.log
FC="python3 tests/fakes/fake_client.py --port $TCP --user lordz"
J="-cores 1 -ram 64 -time 30 -prio 2"
FAILS=0
PIDS=()
WORKER=""
NW=0

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
has() { grep -qF -- "$2" "$1"; }
hasnt() { ! grep -qF -- "$2" "$1"; }
before() { local a b; a=$(grep -nF -- "$2" "$1" | head -1 | cut -d: -f1); b=$(grep -nF -- "$3" "$1" | head -1 | cut -d: -f1); [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ]; }

cleanup() {
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

wait_for() {
    local f=$1 s=$2 t=${3:-5} i=0
    while [ $i -lt $((t * 10)) ]; do
        grep -qF -- "$s" "$f" 2>/dev/null && return 0
        sleep 0.1; i=$((i + 1))
    done
    return 1
}

start_scheduler() {
    ./scheduler $TCP FIFO -discovery-port $UDP >"$LOG" 2>&1 &
    SCHED=$!; PIDS+=("$SCHED")
    wait_for "$LOG" "Listening for incoming connections..." 5
}
use_fake_worker() {     # replaces the previous fake worker
    [ -n "$WORKER" ] && { kill "$WORKER" 2>/dev/null; wait "$WORKER" 2>/dev/null; }
    NW=$((NW + 1))
    python3 tests/fakes/fake_worker.py --port $TCP --cores 8 --ram 8192 "$@" >/tmp/a7_w$NW.log 2>&1 &
    WORKER=$!; PIDS+=("$WORKER")
    wait_for "$LOG" "Worker $((1000 + NW)) connected" 8
}
job_ids() { sed -n 's/.*Job ID assigned: \([0-9]*\).*/\1/p' "$1"; }

echo "== building"
make -s >/dev/null || { echo "FAIL  build"; exit 1; }
pass "build"
start_scheduler

# ================================================================ 1. a dependency is released when it completes
use_fake_worker --job-seconds 2
$FC --wait 5.5 "submit hello $J" "submit hello $J -depends-on 1" "status 2" >/tmp/a7_chain.txt 2>&1
check "submit with -depends-on -> (WAITING on Job 1)" has /tmp/a7_chain.txt "[Client] Job submitted (WAITING on Job 1)."
check "... and gets an id" has /tmp/a7_chain.txt "[Client] Job ID assigned: 2"
check "status of the waiting job" bash -c "grep -qF '[Job 2] Status: WAITING' /tmp/a7_chain.txt && grep -qF '[Job 2] Waiting on: Job 1 (' /tmp/a7_chain.txt"
check "event: released when Job 1 completes" has /tmp/a7_chain.txt "[Event] Job 2 moved from WAITING to QUEUED (dependency satisfied)."
check "... only after Job 1 COMPLETED" before /tmp/a7_chain.txt "[Event] Job 1 COMPLETED successfully." "[Event] Job 2 moved from WAITING"
check "Job 2 then runs and completes" has /tmp/a7_chain.txt "[Event] Job 2 COMPLETED successfully."
check "scheduler logged the release (Track B)" has "$LOG" "Job 2 WAITING -> QUEUED"

# ---------------------------------------------------------------- groups (resolved at submit time)
$FC "submit hello $J -group 7" "submit hello $J -group 7" "submit hello $J -depends-on g7,1" \
    "submit hello $J -group 7" "status 5" "submit hello $J -depends-on g99" >/tmp/a7_group.txt 2>&1
check "g7 expands to the group's current members" has /tmp/a7_group.txt "[Client] Job submitted (WAITING on Jobs 3, 4, 1)."
check "a later member of g7 (Job 6) is not waited for" bash -c "grep -F '[Job 5] Waiting on:' /tmp/a7_group.txt | grep -qvF 'Job 6'"
check "unknown group -> error" has /tmp/a7_group.txt "[Client] Error: unknown group g99."
$FC --wait 4 >/tmp/a7_group2.txt 2>&1
check "the group-waiting job is released once 3 and 4 completed" \
    has /tmp/a7_group2.txt "[Event] Job 5 moved from WAITING to QUEUED (dependency satisfied)."

# ---------------------------------------------------------------- the real ./client
printf 'submit hello %s -depends-on 2\ncrons\n' "$J" | ./client 127.0.0.1 $TCP -user lordz -discovery-port $UDP \
    >/tmp/a7_client.txt 2>&1
check "./client: -depends-on goes through" has /tmp/a7_client.txt "[Client] Job submitted (WAITING on Job 2)."
check "./client: crons with no templates" has /tmp/a7_client.txt "(no cron templates)"

# ================================================================ 2. failure cascade down a chain
use_fake_worker --fail-jobs --job-seconds 1
$FC --wait 3 "submit hello $J" "submit hello $J -depends-on 8" "submit hello $J -depends-on 9" "status 10" \
    >/tmp/a7_fail.txt 2>&1
A=8; B=9; C=10
check "the chain is jobs 8 <- 9 <- 10" bash -c "[ \"\$(job_ids() { sed -n 's/.*Job ID assigned: \([0-9]*\).*/\1/p' \"\$1\"; }; job_ids /tmp/a7_fail.txt | tr '\n' ' ')\" = '8 9 10 ' ]"
check "Job $A fails" has /tmp/a7_fail.txt "[Event] Job $A FAILED."
check "Job $B CANCELLED (dependency Job $A FAILED)" has /tmp/a7_fail.txt "[Event] Job $B CANCELLED (dependency Job $A FAILED)."
check "cascade: Job $C CANCELLED (dependency Job $B CANCELLED)" has /tmp/a7_fail.txt "[Event] Job $C CANCELLED (dependency Job $B CANCELLED)."
$FC "status $C" >/tmp/a7_fail2.txt 2>&1
check "status shows the dependency diagnosis" bash -c "grep -qF 'Job $C [CANCELLED]' /tmp/a7_fail2.txt && grep -qF 'Diagnosis: dependency Job $B CANCELLED' /tmp/a7_fail2.txt"

# ---------------------------------------------------------------- a user cancel cascades too
$FC --wait 1 "submit hello -cores 64 -ram 64 -time 30 -prio 2" "submit hello $J -depends-on 11" "cancel 11" \
    >/tmp/a7_cancel.txt 2>&1
check "cancelling a queued job cancels its dependent" has /tmp/a7_cancel.txt "[Event] Job 12 CANCELLED (dependency Job 11 CANCELLED)."

# ================================================================ 3. cron
use_fake_worker --job-seconds 1
python3 - "$TCP" >/tmp/a7_cron.txt 2>&1 <<'EOF'
import socket, sys, time
sys.path.insert(0, "tests/fakes")
import osnwire as ow
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=10)
events, injected = [], []
def recv():
    while True:
        t, m = ow.recv(s)
        if t == ow.MSG_S_EVENT:
            events.append(m["text"])
            if m["text"].startswith("Cron 1 injected Job"):
                injected.append(time.monotonic())
            continue
        return t, m
def request(t, d=None):
    ow.send(s, t, d)
    return recv()
def say(k, v):
    print("%s=%s" % (k, v), flush=True)
recv_hello = request(ow.MSG_C_HELLO, {"username": "lordz"})
t, m = request(ow.MSG_C_SUBMIT, {"path": "hello", "cores": 1, "ram_mb": 64, "time_s": 30, "prio": 2, "every_s": 1})
say("reply", m["text"].decode().strip())
# collect injections for ~6.4 s
s.settimeout(0.2)
end = time.monotonic() + 6.4
while time.monotonic() < end:
    try:
        recv()
    except socket.timeout:
        pass
s.settimeout(10)
n = len(injected)
say("runs", n)
say("seven_runs", n == 7)
# no drift: run k arrives about (k-1) s after run 1, and errors do not add up
dev = max(abs((t - injected[0]) - k) for k, t in enumerate(injected)) if n else 99
say("max_deviation_ms", int(dev * 1000))
say("no_drift", n >= 6 and dev < 0.25)
say("event_text", any(e == "Cron 1 injected Job %s (run #2)." % e.split()[4] for e in events if "(run #2)" in e))
t, m = request(ow.MSG_C_CRONS)
table = m["text"].decode()
say("crons_header", table.startswith("ID  Every  Runs  User        State      Command"))
say("crons_row", any(l.split()[:2] == ["1", "1s"] and "ACTIVE" in l and "lordz" in l for l in table.splitlines()))
t, m = request(ow.MSG_C_STATUS, {"job_id": int([e for e in events if "(run #2)" in e][0].split()[4])})
say("copy_knows_its_template", "Spawned by: Cron 1 (run #2)" in m["text"].decode())
t, m = request(ow.MSG_C_CANCEL_CRON, {"template_id": 1})
say("cancel", m["status"] == ow.REPLY_OK and "cancelled after" in m["text"].decode()
    and "existing jobs are not affected" in m["text"].decode())
k = len(injected)
s.settimeout(0.2)
end = time.monotonic() + 2.5
while time.monotonic() < end:
    try:
        recv()
    except socket.timeout:
        pass
s.settimeout(10)
say("no_runs_after_cancel", len(injected) == k)
t, m = request(ow.MSG_C_CANCEL_CRON, {"template_id": 1})
say("cancel_again", m["text"].decode().strip() == "[Client] Error: cron template 1 is already cancelled.")
t, m = request(ow.MSG_C_CANCEL_CRON, {"template_id": 99})
say("cancel_unknown", m["text"].decode().strip() == "[Client] Error: no such cron template 99.")
t, m = request(ow.MSG_C_CRONS)
say("crons_cancelled_row", "CANCELLED" in m["text"].decode())
t, m = request(ow.MSG_C_SUBMIT, {"path": "hello", "cores": 1, "ram_mb": 64, "time_s": 30, "prio": 2,
                                 "every_s": 5, "depends": "1"})
say("every_with_depends", "-every cannot be combined with -depends-on" in m["text"].decode())
EOF
check "cron: template registered, first run now" has /tmp/a7_cron.txt "reply=[Client] Cron template registered. Template ID: 1 (every 1s; first run now)."
for k in seven_runs no_drift event_text crons_header crons_row copy_knows_its_template cancel \
         no_runs_after_cancel cancel_again cancel_unknown crons_cancelled_row every_with_depends; do
    check "cron: $k" has /tmp/a7_cron.txt "$k=True"
done
echo "      (runs=$(sed -n 's/^runs=//p' /tmp/a7_cron.txt), worst deviation $(sed -n 's/^max_deviation_ms=//p' /tmp/a7_cron.txt) ms over 6 s)"

# ================================================================ 4. a cron run that finds the queue full is skipped
kill "$WORKER" 2>/dev/null; wait "$WORKER" 2>/dev/null; WORKER=""
kill "$SCHED"; wait "$SCHED" 2>/dev/null
start_scheduler                                    # fresh, and no workers: everything stays QUEUED
python3 - "$TCP" >/tmp/a7_full.txt 2>&1 <<'EOF'
import socket, sys, time
sys.path.insert(0, "tests/fakes")
import osnwire as ow
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=10)
events = []
def recv():
    while True:
        t, m = ow.recv(s)
        if t == ow.MSG_S_EVENT:
            events.append(m["text"])
            continue
        return t, m
def request(t, d=None):
    ow.send(s, t, d)
    return recv()
job = {"path": "hello", "cores": 1, "ram_mb": 64, "time_s": 30, "prio": 2}
request(ow.MSG_C_HELLO, {"username": "lordz"})
ok = sum(1 for _ in range(1024) if request(ow.MSG_C_SUBMIT, job)[1]["status"] == ow.REPLY_OK)
t, m = request(ow.MSG_C_SUBMIT, dict(job, every_s=1))
s.settimeout(0.3)
try:
    while True:
        recv()
except socket.timeout:
    pass
print("filled=%s" % (ok == 1024))
print("skipped_run_1=%s" % ("Cron 1 skipped run #1: queue full." in events))
s.settimeout(10)
request(ow.MSG_C_CANCEL, {"job_id": 1})            # free one slot
s.settimeout(0.3)
end = time.monotonic() + 2.5
while time.monotonic() < end:
    try:
        recv()
    except socket.timeout:
        pass
print("injected_after_space=%s" % any(e.startswith("Cron 1 injected Job 1025 (run #") for e in events))
EOF
for k in filled skipped_run_1 injected_after_space; do check "queue full: $k" has /tmp/a7_full.txt "$k=True"; done

check "scheduler alive at the end" kill -0 "$SCHED"
echo
if [ $FAILS -eq 0 ]; then echo "A7 DEPS+CRON: ALL PASS"; exit 0; fi
echo "A7 DEPS+CRON: $FAILS FAILED (scheduler log: $LOG; outputs in /tmp/a7_*)"
exit 1

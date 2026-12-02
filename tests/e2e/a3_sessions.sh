#!/usr/bin/env bash
# A3 end-to-end test: client login, every command handler, event fan-out,
# submit validation, QUEUE_FULL.
#
#   bash tests/e2e/a3_sessions.sh
#
# Uses ./scheduler (the stub brain on track-a before M1, Track B's after),
# tests/fakes/fake_worker.py and tests/fakes/fake_client.py. Ports 18081/19091.
set -u
cd "$(dirname "$0")/../.." || exit 1

TCP=18081
UDP=19091
LOG=/tmp/a3_sched.log
FC="python3 tests/fakes/fake_client.py --port $TCP"
FAILS=0
PIDS=()

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
has() { grep -qF -- "$2" "$1"; }          # has <file> <fixed string>
hasnt() { ! grep -qF -- "$2" "$1"; }
skip() { echo "SKIP  $*"; }
# Cancel lives in Track B's B5. Until B5 is merged, sched_cancel is a placeholder
# that answers "not implemented yet"; those checks are skipped, not failed.
B5_CANCEL=1
check_cancel() { if [ $B5_CANCEL = 1 ]; then check "$@"; else skip "$1 (needs Track B's B5 cancel)"; fi; }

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

start_scheduler() {
    ./scheduler $TCP FIFO -discovery-port $UDP >"$LOG" 2>&1 &
    SCHED=$!; PIDS+=("$SCHED")
    wait_for "$LOG" "Listening for incoming connections..." 5
}

stop_scheduler() {
    kill "$SCHED" 2>/dev/null; wait "$SCHED" 2>/dev/null
}

echo "== building"
make -s >/dev/null || { echo "FAIL  build"; exit 1; }
pass "build"

# =====================================================================
# Part 1: one scheduler + one fake worker (jobs take 2 s)
# =====================================================================
start_scheduler
python3 tests/fakes/fake_worker.py --port $TCP --cores 4 --ram 2048 --job-seconds 2 >/tmp/a3_w1.log 2>&1 &
W1=$!; PIDS+=("$W1")
check "fake worker registered" wait_for "$LOG" "Worker 1001 connected" 8

# ---------------------------------------------------------------- login rules
python3 - "$TCP" >/tmp/a3_login.txt 2>&1 <<'EOF'
import socket, sys
sys.path.insert(0, "tests/fakes")
import osnwire as ow
port = int(sys.argv[1])
def conn():
    return socket.create_connection(("127.0.0.1", port), timeout=3)
s = conn()
ow.send(s, ow.MSG_C_HELLO, {"username": "bad name!"})
t, m = ow.recv(s); print("invalid:", m["ok"], m["message"])
ow.send(s, ow.MSG_C_HELLO, {"username": "x" * 40})
t, m = ow.recv(s); print("toolong:", m["ok"])
ow.send(s, ow.MSG_C_NODES)
t, m = ow.recv(s); print("before-login:", m["status"], m["text"].decode().strip())
ow.send(s, ow.MSG_C_HELLO, {"username": "lordz"})
t, m = ow.recv(s); print("valid:", m["ok"], m["message"])
s2 = conn()                       # first frame is not C_HELLO
ow.send(s2, ow.MSG_C_STATUS, {"job_id": 1})
t, m = ow.recv(s2); print("first-frame:", m["status"], m["text"].decode().strip())
s3 = conn()                       # a client sending a worker frame is closed
ow.send(s3, ow.MSG_C_HELLO, {"username": "evil"}); ow.recv(s3)
ow.send(s3, ow.MSG_W_HEARTBEAT, {"cpu_load": 1, "njobs": 0, "tel": []})
t, m = ow.recv(s3); print("worker-frame-from-client:", "closed" if t is None else ow.type_name(t))
EOF
check "invalid username -> ok=0 with message" has /tmp/a3_login.txt "invalid: 0 Invalid username: use 1-31 letters, digits, '_', '-', '.'"
check "40-char username -> ok=0, connection kept" has /tmp/a3_login.txt "toolong: 0"
check "request before login -> 'log in first'" has /tmp/a3_login.txt "before-login: 1 [Client] Error: log in first."
check "valid username -> ok=1" has /tmp/a3_login.txt "valid: 1 Logged in as lordz."
check "first frame not HELLO -> 'log in first'" has /tmp/a3_login.txt "first-frame: 1 [Client] Error: log in first."
check "worker frame from a client -> closed" has /tmp/a3_login.txt "worker-frame-from-client: closed"
check "scheduler logged the protocol error" has "$LOG" "unexpected W_HEARTBEAT from a client"
check "login logged" has "$LOG" "Client 'lordz' logged in from 127.0.0.1:"

# ---------------------------------------------------------------- nodes
$FC --user lordz nodes >/tmp/a3_nodes.txt 2>&1
check "nodes: header ruler" has /tmp/a3_nodes.txt "--- Cluster Status ---"
check "nodes: column titles" has /tmp/a3_nodes.txt "ID    Status      Cores (Free/Total)  RAM (Free/Total)  GPU (Free/Total)  Jobs  CPU"
check "nodes: worker 1001 row" has /tmp/a3_nodes.txt "1001  ALIVE       4 / 4               2048 / 2048       0 / 0"
check "nodes: closing ruler" has /tmp/a3_nodes.txt "----------------------"

# ---------------------------------------------------------------- submit + events + logs + status
$FC --user lordz --wait 4 "submit hello -cores 1 -ram 64 -time 5 -prio 1" >/tmp/a3_submit.txt 2>&1
check "submit hello -> Job ID assigned: 1" has /tmp/a3_submit.txt "[Client] Job ID assigned: 1"
check "event: Job 1 RUNNING on Worker 1001." has /tmp/a3_submit.txt "[Event] Job 1 RUNNING on Worker 1001."
check "event: Job 1 COMPLETED successfully." has /tmp/a3_submit.txt "[Event] Job 1 COMPLETED successfully."
$FC --user lordz "logs 1" "status 1" >/tmp/a3_logs.txt 2>&1
check "logs 1 prints the job output" has /tmp/a3_logs.txt "hello from fake job 1"
check "status 1 -> COMPLETED layout" has /tmp/a3_logs.txt "Job 1 [COMPLETED]"
check "status 1 -> owner line" has /tmp/a3_logs.txt "[Job 1] User: lordz"
check "status 1 -> Ran on: Worker 1001" has /tmp/a3_logs.txt "[Job 1] Ran on: Worker 1001"

# ---------------------------------------------------------------- fan-out to every session of a user
$FC --user kg --wait 6 >/tmp/a3_kgA.txt 2>&1 &   PIDS+=($!)
$FC --user kg --wait 6 >/tmp/a3_kgB.txt 2>&1 &   PIDS+=($!)
$FC --user mdot --wait 6 >/tmp/a3_mdot.txt 2>&1 & PIDS+=($!)
wait_for /tmp/a3_kgA.txt "Logged in as kg." 5; wait_for /tmp/a3_kgB.txt "Logged in as kg." 5
wait_for /tmp/a3_mdot.txt "Logged in as mdot." 5
$FC --user kg --wait 3.5 "submit hello -cores 1 -ram 64 -time 5 -prio 2" >/tmp/a3_kgC.txt 2>&1
check "kg (submitter) got Job 2 events" has /tmp/a3_kgC.txt "[Event] Job 2 COMPLETED successfully."
check "kg session A got Job 2 RUNNING" has /tmp/a3_kgA.txt "[Event] Job 2 RUNNING on Worker 1001."
check "kg session A got Job 2 COMPLETED" has /tmp/a3_kgA.txt "[Event] Job 2 COMPLETED successfully."
check "kg session B got Job 2 RUNNING" has /tmp/a3_kgB.txt "[Event] Job 2 RUNNING on Worker 1001."
check "kg session B got Job 2 COMPLETED" has /tmp/a3_kgB.txt "[Event] Job 2 COMPLETED successfully."
check "mdot got none of kg's events" hasnt /tmp/a3_mdot.txt "Job 2"

# ---------------------------------------------------------------- running status + cancel
$FC --user lordz --wait 1 "submit hello -cores 1 -ram 64 -time 5 -prio 1" "sleep 0.8" "status 3" "cancel 3" \
    "sleep 0.5" "status 3" "cancel 3" >/tmp/a3_cancel.txt 2>&1
grep -qF "[Client] Error: not implemented yet." /tmp/a3_cancel.txt && B5_CANCEL=0
check "status of a running job -> RUNNING layout" has /tmp/a3_cancel.txt "Job 3 [RUNNING]"
check "running status shows the worker" has /tmp/a3_cancel.txt "[Job 3] Assigned to: Worker 1001"
check_cancel "cancel running job -> event" has /tmp/a3_cancel.txt "[Event] Job 3 RUNNING -> CANCELLED (requested by lordz)."
check_cancel "status after cancel -> CANCELLED" has /tmp/a3_cancel.txt "Job 3 [CANCELLED]"
check_cancel "second cancel -> error line" has /tmp/a3_cancel.txt "[Client] Error: Job 3"
check_cancel "worker received S_KILL_JOB" wait_for /tmp/a3_w1.log "<- S_KILL_JOB job=3" 3

# ---------------------------------------------------------------- validation errors
touch /tmp/a3_readable.bin
$FC --user lordz \
    "submit /nonexistent/bin -cores 1 -ram 64 -time 5 -prio 1" \
    "submit hello -cores 1 -ram 64 -time 5 -prio 4" \
    "submit hello -cores 0 -ram 64 -time 5 -prio 1" \
    "submit /tmp -cores 1 -ram 64 -time 5 -prio 1" \
    "submit hello -cores 1 -ram 64 -time 5 -prio 1 -every 5 -depends-on 1" \
    "submit hello -cores 1 -ram 64 -time 5 -prio 1 -depends-on 999" \
    "submit hello -cores 1 -ram 64 -time 5 -prio 1 -depends-on 1,,2" \
    "submit /tmp/a3_readable.bin -cores 1 -ram 64 -time 5 -prio 1" \
    "status 999" "logs 999" "crons" "cancel-cron 1" >/tmp/a3_errors.txt 2>&1
check "missing binary -> cannot read binary" has /tmp/a3_errors.txt "[Client] Error: cannot read binary '/nonexistent/bin': No such file or directory."
check "-prio 4 -> error" has /tmp/a3_errors.txt "[Client] Error: -prio must be 1, 2 or 3."
check "-cores 0 -> error" has /tmp/a3_errors.txt "[Client] Error: -cores must be at least 1."
check "directory -> not a regular file" has /tmp/a3_errors.txt "[Client] Error: cannot read binary '/tmp': not a regular file."
check "-every with -depends-on -> error" has /tmp/a3_errors.txt "[Client] Error: -every cannot be combined with -depends-on."
check "-depends-on unknown job -> error" has /tmp/a3_errors.txt "[Client] Error: unknown job 999."
check "-depends-on bad list -> error" has /tmp/a3_errors.txt "[Client] Error: bad -depends-on list '1,,2'"
check "readable regular file -> accepted" has /tmp/a3_errors.txt "[Client] Job ID assigned: 4"
check "status 999 -> no such job" has /tmp/a3_errors.txt "[Client] Error: no such job 999."
check "logs 999 -> no such job" bash -c "[ \$(grep -cF '[Client] Error: no such job 999.' /tmp/a3_errors.txt) -eq 2 ]"
check "crons with no templates" has /tmp/a3_errors.txt "(no cron templates)"
check "cancel-cron unknown -> error" has /tmp/a3_errors.txt "[Client] Error: no such cron template 1."

check "scheduler alive after part 1" kill -0 "$SCHED"
kill "$W1" 2>/dev/null; wait "$W1" 2>/dev/null
stop_scheduler

# =====================================================================
# Part 2: fresh scheduler, NO workers: queue limit and empty logs
# =====================================================================
start_scheduler
python3 - "$TCP" >/tmp/a3_full.txt 2>&1 <<'EOF'
import socket, sys
sys.path.insert(0, "tests/fakes")
import osnwire as ow
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=10)
def recv():                       # events may arrive at any time: skip them here
    while True:
        t, m = ow.recv(s)
        if t != ow.MSG_S_EVENT:
            return t, m
ow.send(s, ow.MSG_C_HELLO, {"username": "lordz"}); recv()
job = {"path": "hello", "cores": 1, "ram_mb": 64, "time_s": 5, "prio": 2}
def submit():
    ow.send(s, ow.MSG_C_SUBMIT, job)
    t, m = recv()
    return m
ok = sum(1 for _ in range(1024) if submit()["status"] == ow.REPLY_OK)
print("accepted:", ok)
m = submit()
print("1025th:", m["status"], m["text"].decode().strip())
ow.send(s, ow.MSG_C_LOGS, {"job_id": 7, "follow": 0})
recv(); t, m = recv()
print("logs-queued:", ow.type_name(t), m["footer"])
ow.send(s, ow.MSG_C_LOGS, {"job_id": 7, "follow": 1})       # queued job: follow waits ...
recv()
ow.send(s, ow.MSG_C_LOGS_STOP, {"job_id": 7})                # ... until stopped (A5)
t, m = recv()
print("logs-follow:", ow.type_name(t), repr(m["footer"]))
ow.send(s, ow.MSG_C_STATUS, {"job_id": 7}); t, m = recv()
print("status-queued:", m["text"].decode().splitlines()[0])
ow.send(s, ow.MSG_C_CANCEL, {"job_id": 1}); t, m = recv()
print("cancel-queued:", m["status"], m["text"].decode().strip())
m = submit()
print("after-cancel:", m["status"], m["value"])
EOF
check "1024 submits accepted with no workers" has /tmp/a3_full.txt "accepted: 1024"
check "1025th -> QUEUE_FULL line" has /tmp/a3_full.txt "1025th: 2 [Client] Queue is full (1024 jobs); job not submitted."
check "logs on a queued job -> (no output yet)" has /tmp/a3_full.txt "logs-queued: S_LOG_END (no output yet)"
check "logs -f on a queued job, then stop -> empty footer" has /tmp/a3_full.txt "logs-follow: S_LOG_END ''"
check "status of a queued job" has /tmp/a3_full.txt "status-queued: [Job 7] Status: QUEUED"
check_cancel "cancel a queued job -> OK" bash -c "grep -qE '^cancel-queued: 0 ' /tmp/a3_full.txt"
check_cancel "cancelling frees a queue slot" has /tmp/a3_full.txt "after-cancel: 0 1025"
check "scheduler alive after part 2" kill -0 "$SCHED"
stop_scheduler

echo
if [ $FAILS -eq 0 ]; then echo "A3 SESSIONS: ALL PASS"; exit 0; fi
echo "A3 SESSIONS: $FAILS FAILED (scheduler log: $LOG)"
echo "---- last 30 lines of $LOG"; tail -30 "$LOG"
exit 1

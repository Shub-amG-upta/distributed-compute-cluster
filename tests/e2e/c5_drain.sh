#!/usr/bin/env bash
# C5 end-to-end test: graceful drain (stdin "drain" and Ctrl+C), SIGTERM,
# losing the scheduler while draining, UDP discovery with fallback, and
# rediscovery after a dropped connection — through the fake scheduler
# (which answers discovery like the real one with --discovery-port).
#
#   bash tests/e2e/c5_drain.sh          (~30 s)
#   C5_PORT=18650 bash tests/e2e/c5_drain.sh   to use other ports
#
# Works with bash 3.2 (macOS) and Linux.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C5_PORT:-18540}
PORT2=$((PORT + 1))          # second fake scheduler, for the discovery tests
DPORT=$((PORT + 1000))       # discovery port answered by fake scheduler 1
DPORT2=$((PORT + 1001))      # discovery port answered by fake scheduler 2
NOPORT=$((PORT + 2000))      # discovery port nobody answers
PY=${PYTHON:-python3}

make worker progs >/dev/null || { echo "FAIL  make worker progs"; exit 1; }

T=$(mktemp -d /tmp/osn_c5.XXXXXX)
export OSN_CACHE_DIR="$T/cache"    # a private cache: never the repo's ./cache
if [ "$(id -u)" -eq 0 ]; then
    chmod 755 "$T"; mkdir -m 755 "$T/bin"; cp tests/bin/* "$T/bin/"; chmod 755 "$T"/bin/*
    JOBPATH=$T/bin
else
    JOBPATH=$PWD/tests/bin
fi
# "nap": a 2-second job that prints before and after
mkdir -m 755 "$T/sp"
printf '#!/bin/sh\necho napping\nsleep 2\necho "nap done"\n' >"$T/sp/nap"
chmod 755 "$T/sp/nap"
JOBS="95001 95002 95003 95004 95005 95006 95007 95008"
SPID=""; S2PID=""; WPID=""; BG=""
cleanup() {
    exec 3>&- 4>&- 2>/dev/null
    for p in $WPID $BG $SPID $S2PID; do kill -9 "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -gt 0 ] 2>/dev/null; then
        for f in "$T"/w*.log "$T"/sched*.log; do echo; echo "---- $f ----"; cat "$f"; done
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
line_of() { grep -nF -- "$2" "$1" | head -1 | cut -d: -f1; }
# in_order <file> <a> <b> [<c>]: first line containing a comes before b (before c)
in_order() {
    local f=$1 a b c; a=$(line_of "$f" "$2"); b=$(line_of "$f" "$3")
    [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] || return 1
    if [ -n "$4" ]; then c=$(line_of "$f" "$4"); [ -n "$c" ] && [ "$b" -lt "$c" ] || return 1; fi
    return 0
}
pid_of() { sed -n "s/.*STARTED job $1 pid \([0-9]*\).*/\1/p" "$T/sched.log" | head -1; }
# wait_exit <pid> <seconds>: wait for a background worker to exit; sets RC (or 255 on timeout)
wait_exit() {
    local i=0 n=$(($2 * 10))
    while [ $i -lt $n ] && kill -0 "$1" 2>/dev/null; do sleep 0.1; i=$((i + 1)); done
    if kill -0 "$1" 2>/dev/null; then RC=255; return 1; fi
    RC=0; wait "$1" || RC=$?
    return 0
}
# start_worker <logname>: a worker connected to fake scheduler 1, its stdin on fd 4
start_worker() {
    exec 4>&- 2>/dev/null
    rm -f "$T/wcmd"; mkfifo "$T/wcmd"
    env PATH="$T/sp:$JOBPATH:$PATH" ./worker 127.0.0.1 "$PORT" -cores 4 -ram 1024 -discovery-port "$DPORT" \
        <"$T/wcmd" >"$T/$1" 2>&1 &
    WPID=$!
    exec 4>"$T/wcmd"
}

for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done
mkfifo "$T/scmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" --discovery-port "$DPORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C5_PORT)"; FAILS=1; exit 1
fi

# The slow discovery cases run in the background meanwhile (each waits ~6 s).
./worker 127.0.0.1 "$PORT2" -cores 1 -ram 64 -discovery-port "$NOPORT" </dev/null >"$T/w_fallback.log" 2>&1 &
BG="$BG $!"; W_FB=$!
./worker -cores 1 -ram 64 -discovery-port "$NOPORT" </dev/null >"$T/w_none.log" 2>&1 &
W_NONE=$!
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT2" </dev/null >"$T/sched2.log" 2>&1 &   # TCP only, no discovery
S2PID=$!
T0=$(date +%s)

echo "== C5: 'drain' typed on the worker (spec 9)"
start_worker w_drain.log
wait_for "$T/sched.log" "-> id 1001" 8
send "start 95001 ticker 15 64"
wait_for "$T/sched.log" "OUT job 95001" 3
echo "drain" >&4
wait_exit "$WPID" 14; WPID=""
check "worker logs 'Draining initiated locally.'" has "$T/w_drain.log" "Draining initiated locally."
check "scheduler receives W_DRAIN" has "$T/sched.log" "DRAIN"
check "heartbeats continue while draining" sh -c "awk '/\] DRAIN\$/ { d = 1 } d && /HB cpu=/ { n++ } END { exit !(n >= 2) }' '$T/sched.log'"
check "the running job finishes normally (result=1)" sh -c "grep -F 'DONE job 95001 ' '$T/sched.log' | grep -q 'result=1'"
check "order: DRAIN, then the job's DONE, then BYE" in_order "$T/sched.log" "] DRAIN" "DONE job 95001 " "BYE reason=DRAINED"
check "worker logs 'Drain complete (0 active jobs). Exiting gracefully.'" has "$T/w_drain.log" "Drain complete (0 active jobs). Exiting gracefully."
check "worker exits 0 (rc=$RC)" [ "$RC" -eq 0 ]
check "no job directory left" [ ! -e /tmp/osn_job_95001 ]

echo "== C5: Ctrl+C (SIGINT) = drain; a second Ctrl+C keeps draining"
start_worker w_int.log
wait_for "$T/sched.log" "-> id 1002" 8
send "start 95002 nap 10 64"
wait_for "$T/sched.log" "OUT job 95002" 3
kill -INT "$WPID"
sleep 0.4
kill -INT "$WPID"
wait_exit "$WPID" 6; WPID=""
check "SIGINT starts the same drain" has "$T/w_int.log" "Draining initiated locally."
check "second SIGINT: 'Already draining (1 active jobs).'" has "$T/w_int.log" "Already draining (1 active jobs)."
check "the job still completes" sh -c "grep -F 'DONE job 95002 ' '$T/sched.log' | grep -q 'result=1'"
check "then BYE, exit 0 (rc=$RC)" sh -c "[ $RC -eq 0 ] && grep -F 'Drain complete' '$T/w_int.log' >/dev/null"

echo "== C5: a job that arrives while draining still runs"
start_worker w_race.log
wait_for "$T/sched.log" "-> id 1003" 8
send "start 95003 nap 10 64"
wait_for "$T/sched.log" "OUT job 95003" 3
echo "drain" >&4
sleep 0.3
send "start 95004 hello 10 64"               # crosses our W_DRAIN on the wire
wait_exit "$WPID" 6; WPID=""
check "logged 'Job 95004 arrived while draining; running it'" has "$T/w_race.log" "Job 95004 arrived while draining; running it"
check "both jobs completed before BYE" sh -c "grep -F 'DONE job 95003 ' '$T/sched.log' | grep -q result=1 && grep -F 'DONE job 95004 ' '$T/sched.log' | grep -q result=1"
check "exit 0 (rc=$RC)" [ "$RC" -eq 0 ]

echo "== C5: drain with no jobs exits at once"
start_worker w_idle.log
wait_for "$T/sched.log" "-> id 1004" 8
echo "drain" >&4
wait_exit "$WPID" 2; WPID=""
check "idle drain: BYE and exit 0 within 2 s (rc=$RC)" sh -c "[ $RC -eq 0 ] && grep -qF 'Drain complete (0 active jobs)' '$T/w_idle.log'"

echo "== C5: SIGTERM = kill jobs and exit now (decision 16, not graceful)"
start_worker w_term.log
wait_for "$T/sched.log" "-> id 1005" 8
send "start 95005 sleeper 60 64"
wait_for "$T/sched.log" "STARTED job 95005" 3
sleep 0.3
P5=$(pid_of 95005)
kill -TERM "$WPID"
wait_exit "$WPID" 1; WPID=""
check "worker exits within 1 s with 0 (rc=$RC)" [ "$RC" -eq 0 ]
check "logs 'SIGTERM: killing 1 job(s) and exiting'" has "$T/w_term.log" "SIGTERM: killing 1 job(s) and exiting"
check "the job process is gone and its dir removed" sh -c "! kill -0 $P5 2>/dev/null && [ ! -e /tmp/osn_job_95005 ]"
check "no W_JOB_DONE and no BYE for it (scheduler rescues the job)" sh -c "! grep -qF 'DONE job 95005 ' '$T/sched.log' && [ \$(grep -c 'BYE reason' '$T/sched.log') -eq 4 ]"

echo "== C5: scheduler lost while draining => kill jobs, exit 1, don't re-register"
start_worker w_lost.log
wait_for "$T/sched.log" "-> id 1006" 8
send "start 95006 sleeper 60 64"
wait_for "$T/sched.log" "STARTED job 95006" 3
sleep 0.3
P6=$(pid_of 95006)
echo "drain" >&4
sleep 0.5
send "drop"
wait_exit "$WPID" 3; WPID=""
check "logs 'Lost connection while draining; killing 1 job(s) and exiting'" has "$T/w_lost.log" "Lost connection while draining; killing 1 job(s) and exiting"
check "exit 1 (rc=$RC)" [ "$RC" -eq 1 ]
check "did not re-register (only one discovery)" [ "$(grep -c 'Looking for scheduler' "$T/w_lost.log")" -eq 1 ]
check "its job was killed" sh -c "! kill -0 $P6 2>/dev/null && [ ! -e /tmp/osn_job_95006 ]"

echo "== C5: discovery (spec 2B / 2C)"
# found by discovery, no address on the command line
env PATH="$JOBPATH:$PATH" ./worker -cores 1 -ram 64 -discovery-port "$DPORT" </dev/null >"$T/w_disc.log" 2>&1 &
WPID=$!
wait_for "$T/w_disc.log" "Registered successfully" 5
check "no address: 'Looking for scheduler via UDP discovery (port $DPORT)...'" has "$T/w_disc.log" "Looking for scheduler via UDP discovery (port $DPORT)..."
check "'Scheduler found at <ip>:$PORT.'" grep -qE "Scheduler found at [0-9.]+:$PORT\." "$T/w_disc.log"
check "the fake scheduler saw the discovery request" has "$T/sched.log" "DISCOVER from"
send "drop"
wait_for "$T/w_disc.log" "Registered successfully. ID: 1008." 6
check "after a dropped connection: rediscovers (2x 'Looking for scheduler')" [ "$(grep -c 'Looking for scheduler via UDP discovery' "$T/w_disc.log")" -ge 2 ]
check "...and re-registers with a new id (1007 -> 1008)" sh -c "grep -qF 'ID: 1007.' '$T/w_disc.log' && grep -qF 'ID: 1008.' '$T/w_disc.log'"
kill -TERM "$WPID"; wait "$WPID" 2>/dev/null; WPID=""

# the two slow background cases started at T0
wait_for "$T/w_fallback.log" "Registered successfully" 9
check "no reply + fallback: 'No discovery reply, using fallback 127.0.0.1:$PORT2.'" has "$T/w_fallback.log" "No discovery reply, using fallback 127.0.0.1:$PORT2."
check "...then registers through the fallback" has "$T/w_fallback.log" "Registered successfully. ID: 1001."
FB_S=$(grep -F "Looking for scheduler" "$T/w_fallback.log" | head -1 | sed 's/^\[\([0-9:]*\)\].*/\1/')
FB_E=$(grep -F "No discovery reply" "$T/w_fallback.log" | head -1 | sed 's/^\[\([0-9:]*\)\].*/\1/')
FB_D=$("$PY" -c "import sys; a, b = [sum(int(x) * m for x, m in zip(t.split(':'), (3600, 60, 1))) for t in sys.argv[1:3]]; print(b - a)" "$FB_S" "$FB_E")
check "...after 3 attempts x 2 s (~6 s; log says ${FB_D}s)" sh -c "[ '$FB_D' -ge 5 ] && [ '$FB_D' -le 8 ]"
kill -TERM "$W_FB" 2>/dev/null
wait_exit "$W_NONE" 9
check "no reply, no fallback: spec error line" has "$T/w_none.log" "Error: no scheduler found via UDP discovery and no fallback address given."
check "...and exit 1 (rc=$RC)" [ "$RC" -eq 1 ]

echo
echo "C5: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

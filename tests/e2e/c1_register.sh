#!/usr/bin/env bash
# C1 end-to-end test: worker CLI, clamping, registration, heartbeats, stdin
# commands, signals and reconnect, against tests/fakes/fake_scheduler.py.
#
#   bash tests/e2e/c1_register.sh            (from the repo root; takes ~20 s)
#   C1_PORT=18600 bash tests/e2e/c1_register.sh   to use other ports
#
# Prints PASS/FAIL per check and exits non-zero if any check failed.
# Works with bash 3.2 (macOS) and Linux; needs python3 and a built ./worker.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C1_PORT:-18500}
PORT2=$((PORT + 1))
DPORT=$((PORT + 1000))      # UDP discovery port the fake scheduler answers
DPORT2=$((PORT + 1001))     # for the second fake scheduler (started late)
NOPORT=$((PORT + 2000))     # a discovery port nobody answers
PY=${PYTHON:-python3}

if [ ! -x ./worker ]; then
    echo "building ./worker ..."
    make worker >/dev/null || { echo "FAIL  make worker"; exit 1; }
fi

T=$(mktemp -d /tmp/osn_c1.XXXXXX)
export OSN_CACHE_DIR="$T/cache"    # a private cache: never the repo's ./cache
SPID=""; WPID=""; S2PID=""; W2PID=""
cleanup() {
    exec 3>&- 4>&- 2>/dev/null
    for p in $WPID $W2PID $SPID $S2PID; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -gt 0 ] 2>/dev/null; then
        echo; echo "---- worker log ----"; cat "$T/worker.log" 2>/dev/null
        echo "---- fake scheduler log ----"; cat "$T/sched.log" 2>/dev/null
    fi
    rm -rf "$T"
}
trap cleanup EXIT

PASSES=0; FAILS=0
check() {   # check "<description>" <command...>
    local desc=$1; shift
    if "$@"; then echo "PASS  $desc"; PASSES=$((PASSES + 1))
    else echo "FAIL  $desc"; FAILS=$((FAILS + 1)); fi
}
has()    { grep -qF -- "$2" "$1"; }          # has <file> <fixed string>
count()  { grep -cF -- "$2" "$1"; }          # count <file> <fixed string>
# wait_for <file> <fixed string> <seconds>: poll until the string appears
wait_for() {
    local i=0 n=$(($3 * 10))
    while [ $i -lt $n ]; do has "$1" "$2" && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
alive() { kill -0 "$1" 2>/dev/null; }
# time (seconds, from the fake scheduler's "[  t.t]" prefix) of the first line containing $2
t_of() { grep -F -- "$2" "$1" | head -1 | sed 's/^\[ *\([0-9.]*\)\].*/\1/'; }
# true if $1 <= $2 <= $3 (decimals)
between() { awk -v lo="$1" -v x="$2" -v hi="$3" 'BEGIN { exit !(x != "" && x >= lo && x <= hi) }'; }

NCPU=$(getconf _NPROCESSORS_ONLN)

echo "== C1: command line"
./worker -cores 2 >"$T/u1" 2>&1;            check "missing -ram => exit 1" [ $? -eq 1 ]
./worker -ram 100 >"$T/u2" 2>&1;            check "missing -cores => exit 1" [ $? -eq 1 ]
check "usage line printed" has "$T/u2" "usage:"
./worker -cores 0 -ram 100 127.0.0.1 1 >"$T/u3" 2>&1; check "-cores 0 => exit 1" [ $? -eq 1 ]
./worker 127.0.0.1 -cores 1 -ram 100 >"$T/u4" 2>&1;    check "ip without port => exit 1" [ $? -eq 1 ]
./worker -cores 1 -ram 100 -bogus 3 >"$T/u5" 2>&1;    check "unknown option => exit 1" [ $? -eq 1 ]
echo "      (no responder, no fallback: 3 discovery attempts of 2 s each...)"
./worker -cores 1 -ram 100 -discovery-port "$NOPORT" >"$T/u6" 2>&1; check "no discovery reply and no address => exit 1" [ $? -eq 1 ]
check "spec error line logged" has "$T/u6" "Error: no scheduler found via UDP discovery and no fallback address given."

echo "== C1: registration, clamping, heartbeats"
mkfifo "$T/scmd" "$T/wcmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" --discovery-port "$DPORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"                      # opening the FIFO's write end lets python start
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C1_PORT)"; FAILS=1; exit 1
fi

./worker 127.0.0.1 "$PORT" -cores 999 -ram 99999999 -gpu 2 -discovery-port "$DPORT" <"$T/wcmd" >"$T/worker.log" 2>&1 &
WPID=$!
exec 4>"$T/wcmd"                      # the worker's stdin: we type commands into fd 4
wait_for "$T/worker.log" "Registered successfully" 5
sleep 5.2                             # heartbeats at ~0, 2, 4 s after registering

check "cores clamp WARNING" has "$T/worker.log" "WARNING: -cores 999 exceeds the $NCPU online CPUs; advertising $NCPU."
check "ram clamp WARNING"   has "$T/worker.log" "WARNING: -ram 99999999MB exceeds physical memory ("
if [ "$(id -u)" -eq 0 ]; then
    check "root: no non-root warning" sh -c "! grep -qF 'not running as root' '$T/worker.log'"
else
    check "non-root WARNING" has "$T/worker.log" "WARNING: not running as root; jobs will run WITHOUT privilege dropping (no chown, no setuid to nobody)."
fi
check "discovery first: 'Looking for scheduler via UDP discovery (port $DPORT)...'" has "$T/worker.log" "[WORKER] Looking for scheduler via UDP discovery (port $DPORT)..."
check "discovery found the scheduler" grep -qE "\[WORKER\] Scheduler found at [0-9.]+:$PORT\." "$T/worker.log"
check "unregistered prefix [WORKER] while connecting" grep -qE "\[WORKER\] Connecting to scheduler at [0-9.]+:$PORT\.\.\." "$T/worker.log"
check "Registered successfully. ID: 1001 (clamped capacity, 2 GPU)" \
      grep -qE "\[WORKER 1001\] Registered successfully\. ID: 1001\. Capacity: $NCPU Cores, [0-9]+MB RAM, 2 GPU\." "$T/worker.log"
check "Heartbeat active line" has "$T/worker.log" "[WORKER 1001] Heartbeat active. Waiting for jobs..."
check "scheduler got clamped REGISTER" grep -qE "REGISTER cores=$NCPU ram=[0-9]+ gpus=2 host=.* -> id 1001" "$T/sched.log"
check "W_CACHE_INV (empty) after register" has "$T/sched.log" "INV n=0 []"
NHB=$(count "$T/sched.log" "HB cpu=")
check "at least 3 heartbeats in ~5 s (got $NHB)" [ "$NHB" -ge 3 ]
check "heartbeat says njobs=0 tel=[]" has "$T/sched.log" "njobs=0 tel=[]"
# spacing between consecutive heartbeats: 2 s +- 0.3
GAPS_OK=$(sed -n 's/^\[ *\([0-9.]*\)\] HB .*/\1/p' "$T/sched.log" |
          awk 'NR > 1 { d = $1 - p; if (d < 1.7 || d > 2.3) bad = 1 } { p = $1 } END { print (NR >= 3 && !bad) ? "yes" : "no" }')
check "heartbeats every 2.0 s (+-0.3)" [ "$GAPS_OK" = yes ]
check "cpu_load is 0..100" sh -c "sed -n 's/.*HB cpu=\([0-9]*\) .*/\1/p' '$T/sched.log' | awk '\$1 > 100 { exit 1 }'"

echo "== C1: stdin commands (drain and Ctrl+C are tested in c5_drain.sh)"
echo "status" >&4
echo "frobnicate" >&4
sleep 0.5
check "status: no active jobs" has "$T/worker.log" "no active jobs (worker 1001, connected)"
check "unknown command => help" has "$T/worker.log" "commands: drain, status"
exec 4>&-                              # EOF on the worker's stdin
sleep 0.5
check "worker keeps running after stdin EOF" alive "$WPID"

echo "== C1: lost connection => re-register with a new id"
echo "drop" >&3
wait_for "$T/sched.log" "-> id 1002" 5
check "Lost connection line" has "$T/worker.log" "Lost connection to scheduler; killing 0 running job(s) and re-registering"
check "re-registered as 1002" has "$T/worker.log" "[WORKER 1002] Registered successfully. ID: 1002."
T_DROP=$(t_of "$T/sched.log" "DISCONNECT worker 1001")
T_REREG=$(t_of "$T/sched.log" "-> id 1002")
DELAY=$(awk -v a="$T_DROP" -v b="$T_REREG" 'BEGIN { printf "%.1f", b - a }')
check "re-registration within 3 s (took ${DELAY}s)" between 0 "$DELAY" 3
check "prefix went back to [WORKER] before re-registering" \
      sh -c "grep -A1 'Lost connection' '$T/worker.log' | grep -qF '[WORKER] Looking for scheduler via UDP discovery'"
sleep 2.5
check "heartbeats continue for 1002" sh -c "awk '/-> id 1002/ { s = 1 } s && /HB cpu=/ { n++ } END { exit !(n >= 1) }' '$T/sched.log'"

echo "== C1: protocol errors => drop the connection and re-register"
echo "raw 0x9999" >&3                 # unknown message type
wait_for "$T/sched.log" "-> id 1003" 5
check "unknown type => protocol error logged" has "$T/worker.log" "Protocol error: unexpected message type 0x9999"
check "unknown type => re-registered as 1003" has "$T/worker.log" "[WORKER 1003] Registered successfully. ID: 1003."
echo "raw 0x0206" >&3                 # S_START_JOB with an empty payload
wait_for "$T/sched.log" "-> id 1004" 5
check "malformed S_START_JOB => protocol error logged" has "$T/worker.log" "Protocol error: malformed S_START_JOB"
check "malformed frame => re-registered as 1004" has "$T/worker.log" "[WORKER 1004] Registered successfully. ID: 1004."
sleep 0.3

echo "== C1: SIGTERM"
kill -TERM "$WPID"
RC=0; wait "$WPID" || RC=$?
WPID=""
check "SIGTERM => exit 0" [ "$RC" -eq 0 ]
check "SIGTERM log line" has "$T/worker.log" "SIGTERM: killing 0 job(s) and exiting"
sleep 0.3
check "scheduler saw the disconnect" has "$T/sched.log" "DISCONNECT worker 1004"

echo "== C1: scheduler not up yet => discovery, fallback, retry every 2 s"
./worker 127.0.0.1 "$PORT2" -cores 1 -ram 64 -discovery-port "$DPORT2" </dev/null >"$T/worker2.log" 2>&1 &
W2PID=$!
sleep 6.8                                   # 3 discovery attempts x 2 s, then the fallback
check "no discovery reply => fallback (after ~6 s)" has "$T/worker2.log" "No discovery reply, using fallback 127.0.0.1:$PORT2."
check "connection refused is logged" has "$T/worker2.log" "Could not connect to 127.0.0.1:$PORT2"
check "retry is logged" has "$T/worker2.log" "Retrying in 2 s..."
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT2" --discovery-port "$DPORT2" </dev/null >"$T/sched2.log" 2>&1 &
S2PID=$!
check "next attempt discovers the scheduler and registers" wait_for "$T/worker2.log" "Registered successfully. ID: 1001." 5
check "...found through discovery this time" grep -qE "Scheduler found at [0-9.]+:$PORT2\." "$T/worker2.log"

echo
echo "C1: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

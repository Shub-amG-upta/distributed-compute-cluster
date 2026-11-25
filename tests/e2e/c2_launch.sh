#!/usr/bin/env bash
# C2 end-to-end test: S_START_JOB through the fake scheduler -> sandboxed launch.
#
#   bash tests/e2e/c2_launch.sh          (normal user: sandbox without privilege drop)
#   sudo bash tests/e2e/c2_launch.sh     (root: also checks nobody + ownership)
#   C2_PORT=18610 bash tests/e2e/c2_launch.sh   to use another port
#
# Until C3 the worker does not reap or clean up finished jobs, so this test removes
# its /tmp/osn_job_92xxx directories itself. Works with bash 3.2 (macOS) and Linux.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C2_PORT:-18510}
PY=${PYTHON:-python3}

make worker progs >/dev/null || { echo "FAIL  make worker progs"; exit 1; }

T=$(mktemp -d /tmp/osn_c2.XXXXXX)
if [ "$(id -u)" -eq 0 ]; then
    # Jobs run as nobody, who usually can't enter your home directory: give the
    # bare commands a copy nobody can reach (a private copy, so no root-owned
    # /tmp/osn_testbin is left behind for your normal user).
    chmod 755 "$T"; mkdir -m 755 "$T/bin"; cp tests/bin/* "$T/bin/"; chmod 755 "$T"/bin/*
    JOBPATH=$T/bin
else
    JOBPATH=$PWD/tests/bin
fi
JOBS="92001 92002 92003 92004 92005 92006"
SPID=""; WPID=""; SLEEPER_PID=""
cleanup() {
    exec 3>&- 4>&- 2>/dev/null
    [ -n "$SLEEPER_PID" ] && kill -KILL -- "-$SLEEPER_PID" 2>/dev/null
    for p in $WPID $SPID; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -gt 0 ] 2>/dev/null; then
        echo; echo "---- worker log ----"; cat "$T/worker.log" 2>/dev/null
        echo "---- fake scheduler log ----"; cat "$T/sched.log" 2>/dev/null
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
has()    { grep -qF -- "$2" "$1" 2>/dev/null; }
hasnt()  { ! grep -qF -- "$2" "$1" 2>/dev/null; }
wait_for() {
    local i=0 n=$(($3 * 10))
    while [ $i -lt $n ]; do has "$1" "$2" && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
sha() { "$PY" -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"; }
# true if path is owned by nobody (compared in Python: on macOS nobody is uid -2 = 4294967294)
owned_by_nobody() { "$PY" -c 'import os,pwd,sys; sys.exit(os.lstat(sys.argv[1]).st_uid != pwd.getpwnam("nobody").pw_uid)' "$1"; }
# pid from the fake scheduler's "STARTED job N pid P" line
pid_of() { sed -n "s/.*STARTED job $1 pid \([0-9]*\).*/\1/p" "$T/sched.log" | head -1; }
send() { echo "$1" >&3; }

IS_ROOT=0; [ "$(id -u)" -eq 0 ] && IS_ROOT=1
# nobody's uid as a C program prints it with %d (-2 on macOS, 65534 on Linux)
NOBODY_UID=$("$PY" -c 'import pwd,ctypes; print(ctypes.c_int32(pwd.getpwnam("nobody").pw_uid).value)')
for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done

mkdir -p "$T/cache"
HELLO_HASH=$(sha tests/bin/hello)
HELLO2_HASH=$(sha tests/bin/hello2)
cp tests/bin/hello "$T/cache/hello-$HELLO_HASH"          # pre-cached (C6 will do this itself)

mkfifo "$T/scmd" "$T/wcmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C2_PORT)"; FAILS=1; exit 1
fi
env PATH="$JOBPATH:$PATH" OSN_CACHE_DIR="$T/cache" \
    ./worker 127.0.0.1 "$PORT" -cores 2 -ram 1024 <"$T/wcmd" >"$T/worker.log" 2>&1 &
WPID=$!
exec 4>"$T/wcmd"
wait_for "$T/sched.log" "-> id 1001" 5

echo "== C2: bare command, limits and environment"
send "start 92001 print_limits 5 256"
wait_for "$T/sched.log" "STARTED job 92001" 3
sleep 0.5
P1=$(pid_of 92001)
check "ASSIGNED, forking... logged" has "$T/worker.log" "Job 92001 ASSIGNED, forking..."
check "started (pid) logged with the same pid as W_JOB_STARTED" has "$T/worker.log" "Job 92001 started (pid $P1)"
check "W_JOB_STARTED reached the scheduler" [ -n "$P1" ]
OUT=/tmp/osn_job_92001/output.log
check "RLIMIT_CPU soft=5 hard=6 (step 3)" has "$OUT" "RLIMIT_CPU soft=5 hard=6"
if [ "$(uname)" = Linux ]; then
    check "RLIMIT_AS = 256 MiB (step 4)" has "$OUT" "RLIMIT_AS soft=268435456 hard=268435456"
fi
check "cwd is the job directory (step 1)" has "$OUT" "osn_job_92001"
check "OSN_CHECKPOINT_DIR set" has "$OUT" "OSN_CHECKPOINT_DIR=/tmp/osn_job_92001/checkpoint"
check "job output NOT in the worker's terminal (spec 5B)" hasnt "$T/worker.log" "RLIMIT_CPU"

echo "== C2: privileges"
send "start 92002 write_probe 5 64"
wait_for "$T/sched.log" "STARTED job 92002" 3
sleep 0.5
OUT=/tmp/osn_job_92002/output.log
check "job cannot write /etc" has "$OUT" "/etc/osn_probe: Permission denied"
check "job can write its own directory" has "$OUT" "./osn_probe_in_job_dir: OK (created!)"
if [ $IS_ROOT -eq 1 ]; then
    check "runs as nobody (step 2)" has "$OUT" "uid=$NOBODY_UID euid=$NOBODY_UID"
    check "job dir owned by nobody (step 1 chown)" owned_by_nobody /tmp/osn_job_92002
    check "output.log owned by nobody" owned_by_nobody "$OUT"
    check "RLIMIT_NPROC = 64 (step 5)" has /tmp/osn_job_92001/output.log "RLIMIT_NPROC soft=64 hard=64"
else
    check "non-root: runs as you (no privilege drop)" has "$OUT" "uid=$(id -u) "
    echo "SKIP  nobody/chown/NPROC checks (run: sudo bash tests/e2e/c2_launch.sh)"
fi

echo "== C2: cached binaries"
send "startcached 92003 tests/bin/hello"
wait_for "$T/sched.log" "STARTED job 92003" 3
sleep 0.5
check "cache hit: no W_CACHE_MISS" hasnt "$T/sched.log" "MISS job 92003"
check "binary copied into the job dir" [ -x /tmp/osn_job_92003/hello ]
check "cached hello ran" has /tmp/osn_job_92003/output.log "Hello from job"

send "startcached 92004 tests/bin/hello2"
wait_for "$T/sched.log" "MISS job 92004" 3
check "cache miss => W_CACHE_MISS with the hash" has "$T/sched.log" "MISS job 92004 hash ${HELLO2_HASH:0:8}..."
check "cache miss logged" has "$T/worker.log" "Cache: missing ${HELLO2_HASH:0:8}..., asking scheduler"
check "nothing started on a miss" hasnt "$T/sched.log" "STARTED job 92004"
cp tests/bin/hello2 "$T/cache/hello2-$HELLO2_HASH"     # what C6 will do when the binary arrives
send "startcached 92004 tests/bin/hello2"              # the repeat S_START_JOB after a miss
wait_for "$T/sched.log" "STARTED job 92004" 3
sleep 0.5
check "repeat START after the miss runs the job" has /tmp/osn_job_92004/output.log "variant 2"

echo "== C2: process group, duplicates, status"
send "start 92005 sleeper 30 64"
wait_for "$T/sched.log" "STARTED job 92005" 3
sleep 0.3
SLEEPER_PID=$(pid_of 92005)
PGID=$(ps -o pgid= -p "$SLEEPER_PID" | tr -d ' ')
check "job leads its own process group (pgid = pid)" [ "$PGID" = "$SLEEPER_PID" ]
if [ $IS_ROOT -eq 1 ]; then
    check "ps shows the job running as nobody" [ "$(ps -o user= -p "$SLEEPER_PID" | tr -d ' ')" = nobody ]
fi
if [ -d "/proc/$SLEEPER_PID/fd" ]; then
    FDS=$(ls "/proc/$SLEEPER_PID/fd" | sort -n | tr '\n' ' ')
    check "job inherited only fds 0 1 2 (no scheduler socket / pipes): $FDS" [ "$FDS" = "0 1 2 " ]
    check "job's stdin is /dev/null" [ "$(readlink "/proc/$SLEEPER_PID/fd/0")" = /dev/null ]
fi
send "start 92005 sleeper 30 64"
sleep 0.5
check "duplicate S_START_JOB ignored" has "$T/worker.log" "Job 92005 is already running here; duplicate S_START_JOB ignored"
check "only one STARTED for 92005" [ "$(grep -c 'STARTED job 92005' "$T/sched.log")" -eq 1 ]
echo "status" >&4
sleep 0.3
check "status lists the running job" has "$T/worker.log" "Job 92005 RUNNING pid $SLEEPER_PID cmd sleeper"
check "heartbeat counts the jobs" grep -qE "HB cpu=[0-9]+ njobs=[1-9]" "$T/sched.log"
kill -KILL -- "-$SLEEPER_PID" 2>/dev/null; SLEEPER_PID=""

echo "== C2: stale job directory (decision 20)"
mkdir -p /tmp/osn_job_92006/leftover
echo old > /tmp/osn_job_92006/leftover/file
send "startcached 92006 tests/bin/hello"
wait_for "$T/sched.log" "STARTED job 92006" 3
sleep 0.5
check "stale directory removed before the job ran" [ ! -e /tmp/osn_job_92006/leftover ]
check "job ran in the fresh directory" has /tmp/osn_job_92006/output.log "Hello from job"

echo
echo "C2: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

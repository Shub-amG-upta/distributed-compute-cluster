#!/usr/bin/env bash
# C7 end-to-end test: worker-side checkpoints (spec §14) through the fake
# scheduler — periodic W_CHECKPOINT without duplicates, the final checkpoint on
# migrate before W_JOB_DONE, a checkpoint placed before start (S_CKPT_PUT ->
# "resumed from 7", no echo), and no checkpoints from a job that writes none.
#
#   bash tests/e2e/c7_ckpt.sh           (~15 s)
#   sudo bash tests/e2e/c7_ckpt.sh      (also: placed files owned by nobody)
#   C7_PORT=18670 bash tests/e2e/c7_ckpt.sh   to use other ports
#
# Works with bash 3.2 (macOS) and Linux.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C7_PORT:-18570}
DPORT=$((PORT + 1000))
PY=${PYTHON:-python3}

make worker progs >/dev/null || { echo "FAIL  make worker progs"; exit 1; }

T=$(mktemp -d /tmp/osn_c7.XXXXXX)
export OSN_CACHE_DIR="$T/cache"
if [ "$(id -u)" -eq 0 ]; then
    chmod 755 "$T"; mkdir -m 755 "$T/bin"; cp tests/bin/* "$T/bin/"; chmod 755 "$T"/bin/*
    JOBPATH=$T/bin
else
    JOBPATH=$PWD/tests/bin
fi
JOBS="97001 97002 97003"
SPID=""; WPID=""
cleanup() {
    exec 3>&- 2>/dev/null
    for p in $WPID $SPID; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -gt 0 ] 2>/dev/null; then
        echo; echo "---- worker log ----"; cat "$T/worker.log"
        echo "---- fake scheduler log ----"; cat "$T/sched.log"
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
# ckpts <job>: the contents of every W_CHECKPOINT for that job, in order, one per line
ckpts() {
    "$PY" - "$T/sched.log" "$1" <<'PYEOF'
import ast, re, sys
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"\[\s*[\d.]+\] CKPT job (\d+) \d+ bytes: (b.*)$", line.rstrip("\n"))
    if m and m.group(1) == sys.argv[2]:
        print(ast.literal_eval(m.group(2)).decode(errors="replace").strip())
PYEOF
}
job_out() {
    "$PY" - "$T/sched.log" "$1" <<'PYEOF'
import ast, re, sys
data = b""
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"\[\s*[\d.]+\] OUT job (\d+): (b.*)$", line.rstrip("\n"))
    if m and m.group(1) == sys.argv[2]:
        data += ast.literal_eval(m.group(2))
sys.stdout.write(data.decode(errors="replace"))
PYEOF
}
line_no() { grep -nF -- "$2" "$1" | head -1 | cut -d: -f1; }
last_line_no() { grep -nF -- "$2" "$1" | tail -1 | cut -d: -f1; }
owned_by_nobody() { "$PY" -c 'import os,pwd,sys; sys.exit(os.lstat(sys.argv[1]).st_uid != pwd.getpwnam("nobody").pw_uid)' "$1"; }

for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done
mkfifo "$T/scmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" --discovery-port "$DPORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C7_PORT)"; FAILS=1; exit 1
fi
env PATH="$JOBPATH:$PATH" ./worker 127.0.0.1 "$PORT" -cores 4 -ram 1024 -discovery-port "$DPORT" \
    </dev/null >"$T/worker.log" 2>&1 &
WPID=$!
wait_for "$T/sched.log" "-> id 1001" 8

echo "== C7: periodic checkpoints"
send "start 97001 ckpt_counter 120 64"
send "start 97003 hello 10 64"
sleep 5.3
C1=$(ckpts 97001 | tr '\n' ' ')
echo "      checkpoints so far: $C1"
check "ckpt_counter's saves arrive as W_CHECKPOINT (>= 4 in ~5 s)" [ "$(ckpts 97001 | wc -l)" -ge 4 ]
check "contents 1, 2, 3, ... in order" sh -c "echo '$C1' | grep -q '^1 2 3 4 '"
check "no duplicates for an unchanged file" [ "$(ckpts 97001 | sort | uniq -d | wc -l)" -eq 0 ]
check "about one per second (the job saves once a second)" \
      sh -c "grep 'CKPT job 97001 ' '$T/sched.log' | sed 's/^\[ *\([0-9.]*\)\].*/\1/' | awk 'NR > 1 && (\$1 - p < 0.4 || \$1 - p > 1.7) { bad = 1 } { p = \$1 } END { exit bad }'"
check "a job that writes no checkpoint sends none (hello)" sh -c "grep -q 'DONE job 97003 ' '$T/sched.log' && ! grep -q 'CKPT job 97003 ' '$T/sched.log'"

echo "== C7: migrate => final checkpoint BEFORE W_JOB_DONE"
send "kill 97001 migrate"
wait_for "$T/sched.log" "DONE job 97001 " 4
OUT1=$(job_out 97001)
N=$(echo "$OUT1" | sed -n 's/^got SIGTERM, saved \([0-9]*\).*/\1/p' | head -1)
LAST=$(ckpts 97001 | tail -1)
check "job printed 'got SIGTERM, saved N' (N=$N)" [ -n "$N" ]
check "the last checkpoint sent is N ($LAST), saved during the SIGTERM" [ "$LAST" = "$N" ]
# (Re-sending an unchanged-content save because rename() made a new inode is checked
#  deterministically in tests/unit/test_ckpt.c; here it depends on tick timing.)
L_CK=$(last_line_no "$T/sched.log" "CKPT job 97001 ")
L_OUT=$(line_no "$T/sched.log" "got SIGTERM")
L_DONE=$(line_no "$T/sched.log" "DONE job 97001 ")
check "order: final output and final checkpoint, then DONE" [ "$L_CK" -lt "$L_DONE" ] && [ "$L_OUT" -lt "$L_DONE" ]
check "DONE reason=MIGRATED" sh -c "grep -F 'DONE job 97001 ' '$T/sched.log' | grep -q 'reason=MIGRATED'"
check "job directory removed after the report" [ ! -e /tmp/osn_job_97001 ]

echo "== C7: checkpoint placed before start (S_CKPT_PUT, then S_START_JOB)"
send "ckpt 97002 7"
send "start 97002 ckpt_counter 120 64"
wait_for "$T/sched.log" "STARTED job 97002" 3
if [ "$(id -u)" -eq 0 ]; then
    sleep 0.2
    check "placed checkpoint dir owned by nobody" owned_by_nobody /tmp/osn_job_97002/checkpoint
    check "placed state file owned by nobody" owned_by_nobody /tmp/osn_job_97002/checkpoint/state
fi
sleep 2.8
OUT2=$(job_out 97002)
check "worker logs 'Job 97002: placed checkpoint (2 bytes) before start'" has "$T/worker.log" "Job 97002: placed checkpoint (2 bytes) before start"
check "the job found it: 'resumed from 7'" sh -c "echo '$OUT2' | head -1 | grep -qx 'resumed from 7'"
check "first checkpoint from it is 8 (the placed 7 is not echoed back)" [ "$(ckpts 97002 | head -1)" = "8" ]
SEVENS=$(ckpts 97002 | grep -cx 7)
check "no checkpoint '7' was sent for job 97002" [ "$SEVENS" -eq 0 ]
send "kill 97002 cancel"
wait_for "$T/sched.log" "DONE job 97002 " 3
check "cancel ends it (reason=CANCELLED)" sh -c "grep -F 'DONE job 97002 ' '$T/sched.log' | grep -q 'reason=CANCELLED'"

echo
echo "C7: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

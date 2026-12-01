#!/usr/bin/env bash
# C4 end-to-end test: live telemetry in heartbeats, S_KILL_JOB (cancel, preempt,
# migrate with SIGTERM -> SIGKILL grace), and silent kill-all on a lost
# connection and on SIGTERM — through the fake scheduler. No sudo needed.
#
#   bash tests/e2e/c4_telemetry_kill.sh       (~30 s)
#   C4_PORT=18640 bash tests/e2e/c4_telemetry_kill.sh   to use another port
#
# Works with bash 3.2 (macOS) and Linux.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C4_PORT:-18530}
DPORT=$((PORT + 1000))   # UDP discovery port (the fake scheduler answers it)
PY=${PYTHON:-python3}

make worker progs >/dev/null || { echo "FAIL  make worker progs"; exit 1; }

T=$(mktemp -d /tmp/osn_c4.XXXXXX)
export OSN_CACHE_DIR="$T/cache"    # a private cache: never the repo's ./cache
if [ "$(id -u)" -eq 0 ]; then
    chmod 755 "$T"; mkdir -m 755 "$T/bin"; cp tests/bin/* "$T/bin/"; chmod 755 "$T"/bin/*
    JOBPATH=$T/bin
else
    JOBPATH=$PWD/tests/bin
fi
JOBS="94001 94002 94003 94004 94005 94006 94007 94008 94009 94010 94011"
SPID=""; WPID=""
cleanup() {
    exec 3>&- 4>&- 2>/dev/null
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
has()   { grep -qF -- "$2" "$1" 2>/dev/null; }
hasnt() { ! grep -qF -- "$2" "$1" 2>/dev/null; }
wait_for() {
    local i=0 n=$(($3 * 10))
    while [ $i -lt $n ]; do has "$1" "$2" && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
send() { echo "$1" >&3; }
pid_of() { sed -n "s/.*STARTED job $1 pid \([0-9]*\).*/\1/p" "$T/sched.log" | head -1; }
done_has() { grep -F "DONE job $1 " "$T/sched.log" | head -1 | grep -qF -- "$2"; }
t_of() { grep -F -- "$1" "$T/sched.log" | head -1 | sed 's/^\[ *\([0-9.]*\)\].*/\1/'; }
between() { awk -v lo="$1" -v x="$2" -v hi="$3" 'BEGIN { exit !(x != "" && x >= lo && x <= hi) }'; }
secs() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.1f", b - a }'; }
job_out() {
    "$PY" - "$T/sched.log" "$1" >"$T/out_$1" <<'PYEOF'
import ast, re, sys
data = b""
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"\[\s*[\d.]+\] OUT job (\d+): (b.*)$", line.rstrip("\n"))
    if m and m.group(1) == sys.argv[2]:
        data += ast.literal_eval(m.group(2))
sys.stdout.write(data.decode(errors="replace"))
PYEOF
}
gone() { ! kill -0 "$1" 2>/dev/null; }
not_zombie() { local s; s=$(ps -o stat= -p "$1" 2>/dev/null | tr -d ' '); case "$s" in Z*) return 1;; esac; return 0; }
# tel <job> <field 1=rss_kb 2=faults 3=cpu_ms>: that value from every heartbeat, one per line
tel() { grep -o "($1, [0-9]*, [0-9]*, [0-9]*)" "$T/sched.log" | tr -d '(),' | awk -v f="$2" '{ print $(f + 1) }'; }
# rising <values...>: at least 3 values, each one larger than the one before
rising() { echo "$1" | awk 'NF { n++; if (n > 1 && $1 <= p) bad = 1; p = $1 } END { exit !(n >= 3 && !bad) }'; }

for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done
mkfifo "$T/scmd" "$T/wcmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" --discovery-port "$DPORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C4_PORT)"; FAILS=1; exit 1
fi
env PATH="$JOBPATH:$PATH" ./worker 127.0.0.1 "$PORT" -cores 4 -ram 4096 -discovery-port "$DPORT" <"$T/wcmd" >"$T/worker.log" 2>&1 &
WPID=$!
exec 4>"$T/wcmd"
wait_for "$T/sched.log" "-> id 1001" 5

echo "== C4: live telemetry in heartbeats (spec 5D)"
send "start 94001 leak 30 2048"
send "start 94011 infinite_loop 30 64"
sleep 7.2                                   # >= 3 heartbeats while both run
RSS=$(tel 94001 1); FLT=$(tel 94001 2); CPU=$(tel 94011 3)
echo "      leak rss_kb per heartbeat: $(echo $RSS)"
echo "      infinite_loop cpu_ms per heartbeat: $(echo $CPU)"
check "leak: RSS rises in every heartbeat (>= 3 samples)" rising "$RSS"
check "leak: RSS grows ~10 MB per 0.5 s (> 50 MB after 7 s)" [ "$(echo "$RSS" | tail -1)" -gt 51200 ]
check "leak: page faults rise (minor faults from touching new pages)" rising "$FLT"
check "infinite_loop: CPU time rises in every heartbeat" rising "$CPU"
check "infinite_loop: ~1 s of CPU per second (> 4000 ms after ~7 s)" [ "$(echo "$CPU" | tail -1)" -gt 4000 ]
echo "status" >&4
sleep 0.3
check "worker 'status' shows live RSS" grep -qE "Job 94001 RUNNING pid [0-9]+ cmd leak rss [1-9][0-9]*KB" "$T/worker.log"
send "kill 94001 cancel"
send "kill 94011 preempt"
wait_for "$T/sched.log" "DONE job 94011 " 3
check "leak cancelled: peak RSS in the report (> 50 MB)" sh -c "grep -F 'DONE job 94001 ' '$T/sched.log' | grep -qE 'peak=([5-9][0-9]{4}|[0-9]{6,})'"
check "heartbeat njobs/telemetry empty again after both ended" sh -c "sleep 2.2; grep 'HB cpu=' '$T/sched.log' | tail -1 | grep -q 'njobs=0 tel=\[\]'"

echo "== C4: cancel and preempt (SIGKILL to the process group)"
send "start 94002 ticker 30 64"
wait_for "$T/sched.log" "OUT job 94002" 3
P2=$(pid_of 94002)
send "kill 94002 cancel"
wait_for "$T/sched.log" "DONE job 94002 " 3
D=$(secs "$(t_of "KILL_JOB job=94002")" "$(t_of "DONE job 94002 ")")
check "cancel: DONE result=3 reason=CANCELLED" done_has 94002 "result=3 reason=CANCELLED"
check "cancel: diag 'Cancelled by request'" done_has 94002 "diag='Cancelled by request'"
check "cancel: report within 1 s (took ${D}s)" between 0 "$D" 1.0
check "cancel: worker logs it" has "$T/worker.log" "Job 94002 killed (cancelled)"
check "cancel: process reaped (no zombie)" not_zombie "$P2"
check "cancel: job directory removed" [ ! -e /tmp/osn_job_94002 ]
send "start 94003 sleeper 30 64"
wait_for "$T/sched.log" "STARTED job 94003" 3
sleep 0.3
send "kill 94003 preempt"
wait_for "$T/sched.log" "DONE job 94003 " 3
check "preempt: DONE result=3 reason=PREEMPTED diag 'Preempted'" done_has 94003 "result=3 reason=PREEMPTED exit=-1 sig=9 diag='Preempted'"

echo "== C4: migrate = SIGTERM, then SIGKILL after 2 s (spec 14)"
send "start 94004 ckpt_counter 60 64"
wait_for "$T/sched.log" "count 3" 6
send "kill 94004 migrate"
wait_for "$T/sched.log" "DONE job 94004 " 4
job_out 94004
D=$(secs "$(t_of "KILL_JOB job=94004")" "$(t_of "DONE job 94004 ")")
check "migrate: worker logs SIGTERM + grace" has "$T/worker.log" "Job 94004 SIGTERM for migration; SIGKILL in 2s"
check "migrate: job caught SIGTERM and saved ('got SIGTERM, saved N')" grep -qE "got SIGTERM, saved [0-9]+" "$T/out_94004"
L_OUT=$(grep -n "OUT job 94004:.*got SIGTERM" "$T/sched.log" | head -1 | cut -d: -f1)
L_DONE=$(grep -nF "DONE job 94004 " "$T/sched.log" | head -1 | cut -d: -f1)
check "migrate: that output arrives BEFORE the DONE report" [ -n "$L_OUT" ] && [ -n "$L_DONE" ] && [ "$L_OUT" -lt "$L_DONE" ]
check "migrate: exit 0 after SIGTERM is still reason=MIGRATED (not COMPLETED)" done_has 94004 "result=3 reason=MIGRATED exit=0"
check "migrate: the job left by itself well within the grace (${D}s)" between 0 "$D" 1.5
check "migrate: no SIGKILL was needed" hasnt "$T/worker.log" "Job 94004 did not exit after SIGTERM"

send "start 94005 ignore_term 60 64"
wait_for "$T/sched.log" "ignoring SIGTERM" 3
send "kill 94005 migrate"
wait_for "$T/sched.log" "DONE job 94005 " 5
D=$(secs "$(t_of "KILL_JOB job=94005")" "$(t_of "DONE job 94005 ")")
check "ignore_term: SIGKILL after the grace (DONE 1.9-3.0 s after the kill: ${D}s)" between 1.9 "$D" 3.0
check "ignore_term: worker logs the escalation" has "$T/worker.log" "Job 94005 did not exit after SIGTERM; sent SIGKILL"
check "ignore_term: reason=MIGRATED sig=9" done_has 94005 "result=3 reason=MIGRATED exit=-1 sig=9 diag='Migrated'"

send "start 94006 ignore_term 60 64"
wait_for "$T/sched.log" "OUT job 94006" 3
send "kill 94006 migrate"
sleep 0.5
send "kill 94006 cancel"                    # cancel during the grace => SIGKILL now
wait_for "$T/sched.log" "DONE job 94006 " 3
D=$(secs "$(t_of "KILL_JOB job=94006 reason=cancel")" "$(t_of "DONE job 94006 ")")
check "cancel during a migrate grace: killed at once (${D}s) as CANCELLED" \
      sh -c "done_has() { grep -F \"DONE job \$1 \" '$T/sched.log' | head -1 | grep -qF -- \"\$2\"; }; done_has 94006 'reason=CANCELLED' && awk -v d='$D' 'BEGIN { exit !(d <= 1.0) }'"

echo "== C4: kills for jobs that aren't running"
send "kill 94999 cancel"
sleep 0.3
check "unknown job id: logged and ignored" has "$T/worker.log" "Kill for unknown Job 94999 ignored (already finished?)"
send "startcached 94007 tests/bin/hello2"   # not in the cache => waiting for its binary
wait_for "$T/sched.log" "MISS job 94007" 3
send "kill 94007 cancel"
wait_for "$T/sched.log" "DONE job 94007 " 3
check "job waiting for its binary: reported CANCELLED at once" done_has 94007 "result=3 reason=CANCELLED"
check "worker still alive and heartbeating" sh -c "kill -0 $WPID && sleep 2.2 && [ \$(grep -c 'HB cpu=' '$T/sched.log') -ge 10 ]"

echo "== C4: lost connection => kill everything silently, re-register"
send "start 94008 sleeper 60 64"
send "start 94009 ticker 60 64"
wait_for "$T/sched.log" "STARTED job 94009" 3
sleep 0.5
P8=$(pid_of 94008); P9=$(pid_of 94009)
send "drop"
wait_for "$T/sched.log" "-> id 1002" 5
sleep 0.3
check "worker logs 'killing 2 running job(s)'" has "$T/worker.log" "Lost connection to scheduler; killing 2 running job(s) and re-registering"
check "both job processes are gone" sh -c "! kill -0 $P8 2>/dev/null && ! kill -0 $P9 2>/dev/null"
check "no zombies left" sh -c "! ps -o stat= -p $P8,$P9 2>/dev/null | grep -q Z"
check "both job directories removed" sh -c "[ ! -e /tmp/osn_job_94008 ] && [ ! -e /tmp/osn_job_94009 ]"
check "NO W_JOB_DONE sent for them (the scheduler rescues them)" sh -c "! grep -qE 'DONE job 9400[89] ' '$T/sched.log'"
check "re-registered as 1002 with njobs=0" sh -c "sleep 0.3; grep 'HB cpu=' '$T/sched.log' | tail -1 | grep -q 'njobs=0'"

echo "== C4: SIGTERM on the worker kills its jobs too"
send "start 94010 sleeper 60 64"
wait_for "$T/sched.log" "STARTED job 94010" 3
sleep 0.3
P10=$(pid_of 94010)
kill -TERM "$WPID"
RC=0; wait "$WPID" || RC=$?
WPID=""
check "worker exits 0" [ "$RC" -eq 0 ]
check "its job is gone, not orphaned" gone "$P10"
check "its directory is removed" [ ! -e /tmp/osn_job_94010 ]
check "no W_JOB_DONE for it" hasnt "$T/sched.log" "DONE job 94010 "

echo
echo "C4: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

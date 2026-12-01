#!/usr/bin/env bash
# C3 end-to-end test: live output streaming, wall-clock deadlines, reaping
# (no zombies), crash diagnoses, report order and cleanup — through the fake
# scheduler. No sudo needed (sudo works too).
#
#   bash tests/e2e/c3_jobs.sh             (~15 s)
#   C3_PORT=18630 bash tests/e2e/c3_jobs.sh   to use another port
#
# Works with bash 3.2 (macOS) and Linux.

cd "$(dirname "$0")/../.." || exit 1
PORT=${C3_PORT:-18520}
DPORT=$((PORT + 1000))   # UDP discovery port (the fake scheduler answers it)
PY=${PYTHON:-python3}

make worker progs >/dev/null || { echo "FAIL  make worker progs"; exit 1; }

T=$(mktemp -d /tmp/osn_c3.XXXXXX)
export OSN_CACHE_DIR="$T/cache"    # a private cache: never the repo's ./cache
if [ "$(id -u)" -eq 0 ]; then
    # jobs run as nobody, who usually can't enter your home directory
    chmod 755 "$T"; mkdir -m 755 "$T/bin"; cp tests/bin/* "$T/bin/"; chmod 755 "$T"/bin/*
    JOBPATH=$T/bin
else
    JOBPATH=$PWD/tests/bin
fi
JOBS="93001 93002 93003 93004 93005 93006 93007 93008 93009 93010 93011 93012"
BURST=""; i=93100; while [ $i -lt 93120 ]; do BURST="$BURST $i"; i=$((i + 1)); done
JOBS="$JOBS$BURST"
SPID=""; WPID=""
cleanup() {
    exec 3>&- 2>/dev/null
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
done_line() { grep -F "DONE job $1 " "$T/sched.log" | head -1; }
# t_of <fixed string>: the fake scheduler's timestamp of the first line containing it
t_of() { grep -F -- "$1" "$T/sched.log" | head -1 | sed 's/^\[ *\([0-9.]*\)\].*/\1/'; }
between() { awk -v lo="$1" -v x="$2" -v hi="$3" 'BEGIN { exit !(x != "" && x >= lo && x <= hi) }'; }
# everything job N printed, reassembled from its W_JOB_OUTPUT messages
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
out_has() { job_out "$1"; grep -qF -- "$2" "$T/out_$1"; }
# done_has <job> <fixed string>: the job's DONE line contains it
done_has() { done_line "$1" | grep -qF -- "$2"; }
# not_zombie <pid>: the process is gone (reaped), or at least not in state Z
not_zombie() { local s; s=$(ps -o stat= -p "$1" 2>/dev/null | tr -d ' '); case "$s" in Z*) return 1;; esac; return 0; }
sig() { "$PY" -c "import signal; print(int(signal.$1))"; }

for j in $JOBS; do rm -rf "/tmp/osn_job_$j"; done
# "spawner": a job whose child outlives it (starts a background sleep, exits at once)
mkdir -m 755 "$T/sp"
printf '#!/bin/sh\nsleep 300 &\necho "spawned $!"\n' >"$T/sp/spawner"
chmod 755 "$T/sp/spawner"
mkfifo "$T/scmd"
"$PY" -u tests/fakes/fake_scheduler.py --port "$PORT" --discovery-port "$DPORT" <"$T/scmd" >"$T/sched.log" 2>&1 &
SPID=$!
exec 3>"$T/scmd"
if ! wait_for "$T/sched.log" "listening on port $PORT" 5; then
    echo "FAIL  fake scheduler did not start (port $PORT busy? set C3_PORT)"; FAILS=1; exit 1
fi
env PATH="$T/sp:$JOBPATH:$PATH" ./worker 127.0.0.1 "$PORT" -cores 4 -ram 2048 -discovery-port "$DPORT" </dev/null >"$T/worker.log" 2>&1 &
WPID=$!
wait_for "$T/sched.log" "-> id 1001" 5

# Start everything at once; the fake scheduler doesn't enforce capacity.
send "start 93001 hello 10 64"
send "start 93002 ticker 15 64"
send "start 93003 infinite_loop 3 64"
send "start 93004 sleeper 2 64"
send "start 93005 segv 10 64"
send "start 93006 fpe 10 64"
send "start 93007 abort_me 10 64"
send "start 93008 exit3 10 64"
send "start 93009 osn_no_such_cmd 10 64"
send "start 93010 stderr_only 10 64"
send "start 93011 leak 20 64"
send "start 93012 spawner 10 64"
wait_for "$T/sched.log" "DONE job 93002" 14      # ticker runs ~10 s; everything else ends sooner
sleep 0.5

echo "== C3: completed job, report order"
check "hello: output streamed" out_has 93001 "Hello from job"
check "hello: DONE result=1 reason=EXITED" done_has 93001 "result=1 reason=EXITED exit=0 sig=0 diag=''"
L_OUT=$(grep -nF "OUT job 93001:" "$T/sched.log" | tail -1 | cut -d: -f1)
L_DONE=$(grep -nF "DONE job 93001 " "$T/sched.log" | head -1 | cut -d: -f1)
check "hello: all output arrives BEFORE the DONE report" [ -n "$L_OUT" ] && [ -n "$L_DONE" ] && [ "$L_OUT" -lt "$L_DONE" ]
check "worker logs 'Job 93001 finished: exit code 0'" has "$T/worker.log" "Job 93001 finished: exit code 0"
check "peak RSS reported (> 0 KB)" sh -c "grep -F 'DONE job 93001 ' '$T/sched.log' | grep -qE 'peak=[1-9]'"

echo "== C3: live streaming"
NOUT=$(grep -cF "OUT job 93002:" "$T/sched.log")
check "ticker: at least 5 separate OUT messages (got $NOUT)" [ "$NOUT" -ge 5 ]
GAPS_OK=$(grep -F "OUT job 93002:" "$T/sched.log" | sed 's/^\[ *\([0-9.]*\)\].*/\1/' |
          awk 'NR > 1 && $1 - p >= 0.4 { ok++ } { p = $1 } END { print (ok >= 4) ? "yes" : "no" }')
check "ticker: OUT messages spread over time (>= 0.4 s apart), not dumped at the end" [ "$GAPS_OK" = yes ]
job_out 93002
check "ticker: complete output (tick 1 .. ticker done)" sh -c "grep -qF 'tick 1' '$T/out_93002' && grep -qF 'ticker done' '$T/out_93002'"
check "ticker: DONE is the last message for the job" \
      [ "$(grep -F 'job 93002' "$T/sched.log" | grep -vF -- '->' | tail -1 | grep -c 'DONE job 93002')" -eq 1 ]

echo "== C3: wall-clock deadline"
T_S=$(t_of "STARTED job 93003"); T_D=$(t_of "DONE job 93003 ")
DUR=$(awk -v a="$T_S" -v b="$T_D" 'BEGIN { printf "%.1f", b - a }')
check "infinite_loop time 3: TIMEOUT diagnosis" done_has 93003 "result=2 reason=TIMEOUT"
check "infinite_loop: diag 'Wall-clock timeout exceeded (3s limit)'" done_has 93003 "diag='Wall-clock timeout exceeded (3s limit)'"
check "infinite_loop: killed after 2.9-4.0 s (took ${DUR}s)" between 2.9 "$DUR" 4.0
check "worker logs the kill" has "$T/worker.log" "Job 93003 killed (wall-clock timeout 3s)"
check "infinite_loop: CPU time reported (> 2000 ms)" sh -c "grep -F 'DONE job 93003 ' '$T/sched.log' | grep -qE 'cpu=([2-9][0-9]{3}|[0-9]{5,})'"
T_S=$(t_of "STARTED job 93004"); T_D=$(t_of "DONE job 93004 ")
DUR=$(awk -v a="$T_S" -v b="$T_D" 'BEGIN { printf "%.1f", b - a }')
check "sleeper time 2: TIMEOUT although it uses no CPU (wall-clock, not RLIMIT_CPU)" \
      done_has 93004 "diag='Wall-clock timeout exceeded (2s limit)'"
check "sleeper: killed after 1.9-3.0 s (took ${DUR}s)" between 1.9 "$DUR" 3.0

echo "== C3: crash diagnoses (spec 5E)"
check "segv"        done_has 93005 "reason=SIGNALED exit=-1 sig=$(sig SIGSEGV) diag='Terminated by signal $(sig SIGSEGV) (SIGSEGV - Segmentation Fault)'"
check "fpe"         done_has 93006 "diag='Terminated by signal $(sig SIGFPE) (SIGFPE - Floating Point Exception)'"
check "abort_me"    done_has 93007 "diag='Terminated by signal $(sig SIGABRT) (SIGABRT - Aborted)'"
check "exit3"       done_has 93008 "result=2 reason=EXITED exit=3 sig=0 diag='Exited with code 3'"
check "no such command => 127" done_has 93009 "reason=EXEC_FAILED exit=127 sig=0 diag='Exited with code 127 (command not found)'"
check "segv: its output before the crash was still delivered" out_has 93005 "about to dereference NULL"
if [ "$(uname)" = Darwin ]; then
    check "leak ram 64: macOS RSS limit => MEMORY" done_has 93011 "reason=MEMORY"
    check "leak: diag 'Memory limit exceeded (64MB limit)'" done_has 93011 "diag='Memory limit exceeded (64MB limit)'"
else
    check "leak ram 64: RLIMIT_AS makes malloc fail" out_has 93011 "malloc failed after"
    check "leak: exits by itself with code 1" done_has 93011 "reason=EXITED exit=1"
fi

echo "== C3: stderr is captured, nothing reaches the worker's terminal"
check "stderr_only: lines arrive in OUT" out_has 93010 "stderr line 1"
check "stderr_only: DONE result=1" done_has 93010 "result=1"
check "worker's own output has no job output" sh -c "! grep -qE 'stderr line|tick [0-9]|Hello from job|spinning' '$T/worker.log'"

echo "== C3: reaping and cleanup"
ALL_REAPED=yes; ALL_GONE=yes
for j in 93001 93002 93003 93004 93005 93006 93007 93008 93009 93010 93011; do
    P=$(pid_of $j)
    [ -n "$P" ] && ! not_zombie "$P" && ALL_REAPED="no ($j is a zombie)"
    [ -e "/tmp/osn_job_$j" ] && ALL_GONE="no (/tmp/osn_job_$j exists)"
done
check "no zombies: every job process was reaped ($ALL_REAPED)" [ "$ALL_REAPED" = yes ]
check "every job directory removed after its report ($ALL_GONE)" [ "$ALL_GONE" = yes ]
check "every job got exactly one DONE" [ "$(grep -c 'DONE job 930' "$T/sched.log")" -eq 12 ]
T_LAST=$(sed -n 's/^\[ *\([0-9.]*\)\] DONE job .*/\1/p' "$T/sched.log" | tail -1)
sleep 2.2                                          # at least one more heartbeat
check "heartbeat back to njobs=0 after all jobs ended" \
      sh -c "awk -v t='$T_LAST' '/HB cpu=/ { sub(/^\\[ */, \"\"); split(\$0, a, \"]\"); if (a[1] + 0 > t + 0) last = \$0 } END { exit !(last ~ /njobs=0/) }' '$T/sched.log'"

echo "== C3: leftover child processes are killed with the job"
job_out 93012
CHILD=$(sed -n 's/^spawned \([0-9]*\).*/\1/p' "$T/out_93012" | head -1)
check "spawner job completed" done_has 93012 "result=1"
check "its background child (pid $CHILD) was killed with the job's process group" \
      sh -c "[ -n '$CHILD' ] && ! kill -0 '$CHILD' 2>/dev/null"

echo "== C3: 20 jobs ending at once (SIGCHLDs coalesce; the wait loop must still get all)"
for j in $BURST; do send "start $j hello 10 64"; done
i=0; while [ $i -lt 50 ] && [ "$(grep -c 'DONE job 931' "$T/sched.log")" -lt 20 ]; do sleep 0.1; i=$((i + 1)); done
NB=$(grep -c 'DONE job 931' "$T/sched.log")
check "all 20 burst jobs reported DONE (got $NB)" [ "$NB" -eq 20 ]
BZ=0; BD=0
for j in $BURST; do
    P=$(pid_of $j); [ -n "$P" ] && ! not_zombie "$P" && BZ=$((BZ + 1))
    [ -e "/tmp/osn_job_$j" ] && BD=$((BD + 1))
done
check "burst: no zombies ($BZ), no leftover directories ($BD)" [ "$BZ" -eq 0 ] && [ "$BD" -eq 0 ]

echo
echo "C3: $PASSES passed, $FAILS failed"
[ "$FAILS" -eq 0 ]

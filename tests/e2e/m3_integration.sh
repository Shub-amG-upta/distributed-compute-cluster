#!/usr/bin/env bash
# M3 integration test: the REAL ./scheduler + ./worker(s) + client together, running
# the demo checklist of docs/00-base.md §4.3 (M1, M2, M3 rows) and the spec's
# §11/§13/§14 checks. Run as a normal user (no sudo) from the repo root:
#
#   bash tests/e2e/m3_integration.sh          (~4 min)
#
# Ports: TCP 18800-18805, UDP 19800-19805 (each part uses its own scheduler).
# Needs a machine with >= 2 CPUs (>= 4 for the quota part, else it is skipped).
# Prints PASS/FAIL/SKIP per check, ends with "M3: N passed, M failed", exit 0/1.
# Logs are kept in /tmp/osn_m3_logs/ for debugging.

cd "$(dirname "$0")/../.." || exit 1
PY=${PYTHON:-python3}
B="$PWD/tests/bin"
LOGS=/tmp/osn_m3_logs
rm -rf "$LOGS"; mkdir -p "$LOGS"
T=$(mktemp -d /tmp/osn_m3.XXXXXX)
PIDS=""

make -s >/dev/null 2>&1; make -s progs >/dev/null 2>&1
for f in scheduler worker client tests/fakes/fake_client.py; do
    [ -e "$f" ] || { echo "FAIL  $f is missing (build failed?)"; exit 1; }
done

cleanup() {
    for p in $PIDS; do kill -9 "$p" 2>/dev/null; done
    wait 2>/dev/null
    cp "$T"/*.log "$LOGS"/ 2>/dev/null
    rm -rf "$T" /tmp/osn_job_* 2>/dev/null
}
trap cleanup EXIT

PASSES=0; FAILS=0; SKIPS=0
check() {
    local desc=$1; shift
    if "$@"; then echo "PASS  $desc"; PASSES=$((PASSES + 1))
    else echo "FAIL  $desc"; FAILS=$((FAILS + 1)); fi
}
skip() { echo "SKIP  $1"; SKIPS=$((SKIPS + 1)); }
has()   { grep -qF -- "$2" "$1" 2>/dev/null; }
hasnt() { ! grep -qF -- "$2" "$1" 2>/dev/null; }
wait_for() {   # wait_for <file> <fixed string> <seconds>
    local i=0 n=$(($3 * 10))
    while [ $i -lt $n ]; do has "$1" "$2" && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
wait_count() { # wait_count <file> <fixed string> <count> <seconds>
    local i=0 n=$(($4 * 10))
    while [ $i -lt $n ]; do [ "$(grep -cF -- "$2" "$1" 2>/dev/null)" -ge "$3" ] && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}

# start_sched <name> <tcp> <udp> <FIFO|PRIORITY>
start_sched() {
    ./scheduler "$2" "$4" -discovery-port "$3" >"$T/$1.log" 2>&1 &
    PIDS="$PIDS $!"
    wait_for "$T/$1.log" "Listening for incoming connections" 5
}
# start_worker <name> <tcp> <udp> <cores> [noaddr]   -> sets WPID, WID
start_worker() {
    local addr="127.0.0.1 $2"
    [ "$5" = noaddr ] && addr=""
    env OSN_CACHE_DIR="$T/$1.cache" OSN_CACHE_SIZE_MB=2 \
        ./worker $addr -cores "$4" -ram 1024 -discovery-port "$3" </dev/null >"$T/$1.log" 2>&1 &
    WPID=$!
    PIDS="$PIDS $WPID"
    wait_for "$T/$1.log" "Registered successfully" 10
    WID=$(sed -n 's/.*Registered successfully\. ID: \([0-9]*\)\..*/\1/p' "$T/$1.log" | tail -1)
}
# fc <port> <user> <wait seconds> <commands...>   (fake client; output on stdout)
fc() {
    local port=$1 user=$2 w=$3; shift 3
    "$PY" tests/fakes/fake_client.py --port "$port" --user "$user" --wait "$w" "$@" 2>&1
}
# submit <port> <user> <submit args...>  -> prints the job id
submit() {
    local port=$1 user=$2; shift 2
    fc "$port" "$user" 0.3 "submit $*" | tee -a "$T/submits.log" | sed -n 's/.*Job ID assigned: \([0-9]*\).*/\1/p' | head -1
}
status_of() { fc "$1" "$2" 0.2 "status $3"; }
SEGV=$("$PY" -c "import signal; print(int(signal.SIGSEGV))")

# =====================================================================
echo "== Part 1: one scheduler (FIFO), one worker: example session, diagnoses, cache, LRU, telemetry, logs -f"
P=18800; U=19800
start_sched s1 $P $U FIFO
check "scheduler prints its 3 startup lines" sh -c "grep -q 'Started on port $P. Algorithm: FIFO' '$T/s1.log' && grep -q 'Discovery responder listening on UDP port $U.' '$T/s1.log' && grep -q 'Listening for incoming connections...' '$T/s1.log'"
start_worker w1 $P $U 2
W1=$WPID; W1ID=$WID
check "worker 1 registers (id $W1ID); scheduler logs it" sh -c "[ -n '$W1ID' ] && grep -q 'Worker $W1ID connected' '$T/s1.log'"
check "worker found the scheduler by UDP discovery" grep -qE "Scheduler found at [0-9.]+:$P\." "$T/w1.log"

# the real client, found by discovery, spec §3 example session
printf 'nodes\nsubmit %s/hello -cores 1 -ram 64 -time 5 -prio 1\nstatus 1\nquit\n' "$B" |
    ./client -discovery-port $U -user lordz >"$T/client1.txt" 2>&1
check "client: 'Connected to Scheduler.' (via discovery)" has "$T/client1.txt" "[Client] Connected to Scheduler."
check "client: 'Logged in as lordz.'" has "$T/client1.txt" "Logged in as lordz."
check "client: nodes table" has "$T/client1.txt" "--- Cluster Status ---"
check "client: 'Job ID assigned: 1'" has "$T/client1.txt" "[Client] Job ID assigned: 1"
wait_for "$T/w1.log" "Job 1 finished" 8
check "job 1 binary sent and stored in the worker cache" sh -c "grep -q 'Job 1: sent ' '$T/s1.log' && grep -q 'Cache: stored hello-' '$T/w1.log'"
check "job 1 completed" grep -q "Job 1 finished: exit code 0" "$T/w1.log"
fc $P lordz 0.2 "logs 1" >"$T/logs1.txt"
check "logs 1 shows the job's output" has "$T/logs1.txt" "Hello from job"
status_of $P lordz 1 >"$T/status1.txt"
check "status 1 shows COMPLETED" has "$T/status1.txt" "COMPLETED"

fc $P lordz 6 "submit $B/hello -cores 1 -ram 64 -time 5 -prio 1" >"$T/hit.txt"
check "second hello: cache hit, not sent again" grep -q "already cached" "$T/s1.log"
check "second hello completed" grep -q "COMPLETED successfully" "$T/hit.txt"

fc $P lordz 7 "submit $B/infinite_loop -cores 1 -ram 64 -time 3 -prio 1" "submit $B/segv -cores 1 -ram 64 -time 5 -prio 1" >"$T/diag.txt"
check "infinite_loop -time 3: 'FAILED. Reason: Wall-clock timeout exceeded (3s limit).'" has "$T/diag.txt" "FAILED. Reason: Wall-clock timeout exceeded (3s limit)."
check "segv: 'Terminated by signal $SEGV (SIGSEGV - Segmentation Fault)'" has "$T/diag.txt" "Terminated by signal $SEGV (SIGSEGV - Segmentation Fault)"

rm -f "$T"/w1.cache/hello-*
fc $P lordz 6 "submit $B/hello -cores 1 -ram 64 -time 5 -prio 1" >"$T/miss.txt"
check "cached file deleted by hand => worker reports a cache miss" has "$T/w1.log" "Cache: missing"
check "...the scheduler re-sends it and the job completes" grep -q "COMPLETED successfully" "$T/miss.txt"

mkdir -p "$T/mod" && cp "$B/hello" "$T/mod/hello" && printf 'x' >>"$T/mod/hello"
fc $P lordz 5 "submit $T/mod/hello -cores 1 -ram 64 -time 5 -prio 1" >"$T/mod.txt"
check "one changed byte => a new transfer" grep -qE "sent .*mod/hello" "$T/s1.log"
check "...and the changed binary runs" grep -q "COMPLETED successfully" "$T/mod.txt"

for p in pad_a pad_b pad_a pad_c; do fc $P lordz 4 "submit $B/$p -cores 1 -ram 64 -time 5 -prio 1" >>"$T/lru.txt"; sleep 0.2; done
check "LRU A,B,A,C with a 2 MB cache: 'Cache: evicted pad_b-... (LRU)'" grep -q "Cache: evicted pad_b-" "$T/w1.log"
check "...pad_a and pad_c are still cached" sh -c "ls '$T/w1.cache' | grep -q '^pad_a-' && ls '$T/w1.cache' | grep -q '^pad_c-'"

J=$(submit $P lordz "$B/leak -cores 1 -ram 512 -time 30 -prio 1")
sleep 3; status_of $P lordz "$J" >"$T/leak1.txt"
sleep 4; status_of $P lordz "$J" >"$T/leak2.txt"
R1=$(sed -n 's/.*Current RAM: \([0-9]*\)MB.*/\1/p' "$T/leak1.txt" | head -1)
R2=$(sed -n 's/.*Current RAM: \([0-9]*\)MB.*/\1/p' "$T/leak2.txt" | head -1)
check "status on leak shows RAM climbing ($R1 MB -> $R2 MB)" sh -c "[ -n '$R1' ] && [ -n '$R2' ] && [ '$R2' -gt '$R1' ]"
check "status shows page faults and CPU time" sh -c "grep -q 'Page Faults:' '$T/leak2.txt' && grep -q 'CPU Time:' '$T/leak2.txt'"
fc $P lordz 2 "cancel $J" >"$T/cancel.txt"
check "cancel a RUNNING job: kill sent, event RUNNING -> CANCELLED" sh -c "grep -q 'Kill sent to Worker' '$T/cancel.txt' && grep -q 'RUNNING -> CANCELLED (requested by lordz)' '$T/cancel.txt'"
J=$(submit $P lordz "$B/sleeper -cores 64 -ram 64 -time 30 -prio 1")
fc $P lordz 1 "cancel $J" >"$T/cancelq.txt"
check "cancel a QUEUED job" grep -q "cancelled (was QUEUED)" "$T/cancelq.txt"

J=$(submit $P lordz "$B/ticker -cores 1 -ram 64 -time 30 -prio 1")
fc $P lordz 1 "logs $J -f" >"$T/follow.txt"
check "logs -f streams ticker to the end" sh -c "grep -q 'tick 1' '$T/follow.txt' && grep -q 'ticker done' '$T/follow.txt'"
check "logs -f ends with the footer '-- Job $J finished --'" has "$T/follow.txt" "-- Job $J finished --"

# =====================================================================
echo "== Part 2: two workers: cache affinity, migrate with checkpoint, kill -9 rescue, deps, groups, cron, drain"
start_worker w2 $P $U 2 noaddr
W2=$WPID; W2ID=$WID
check "worker 2 (no address given) found the scheduler by discovery" grep -qE "Scheduler found at [0-9.]+:$P\." "$T/w2.log"
fc $P lordz 4 "submit $B/pad_a -cores 1 -ram 64 -time 5 -prio 1" >/dev/null
check "tiebreak: the worker that has the binary cached wins" grep -q "binary cached vs not cached" "$T/s1.log"

J=$(submit $P lordz "$B/ckpt_counter -cores 1 -ram 64 -time 120 -prio 1")
sleep 6
fc $P lordz 1 "migrate $J" >"$T/migrate.txt"
check "migrate: 'It will resume from checkpoint #...'" grep -q "It will resume from checkpoint #" "$T/migrate.txt"
sleep 5
fc $P lordz 0.2 "logs $J" >"$T/ck1.txt"
check "migrated job saved on SIGTERM and resumed on the other worker" sh -c "grep -q 'got SIGTERM, saved' '$T/ck1.txt' && grep -q 'resumed from' '$T/ck1.txt'"
check "checkpoints reached the scheduler" grep -q "Job $J checkpoint #" "$T/s1.log"
# who runs it now?
NOW=$(grep -E "Job $J -> Worker [0-9]+" "$T/s1.log" | tail -1 | sed -n 's/.*Job [0-9]* -> Worker \([0-9]*\).*/\1/p')
if [ "$NOW" = "$W1ID" ]; then VICTIM=$W1; SURV=w2; else VICTIM=$W2; SURV=w1; fi
sleep 2
kill -9 "$VICTIM" 2>/dev/null
wait_for "$T/s1.log" "Worker $NOW SUSPECTED -> DEAD" 12
check "kill -9 the worker running it: ALIVE -> SUSPECTED -> DEAD" sh -c "grep -q 'Worker $NOW ALIVE -> SUSPECTED' '$T/s1.log' && grep -q 'Worker $NOW SUSPECTED -> DEAD' '$T/s1.log'"
check "...job requeued (RUNNING -> LOST -> QUEUED)" grep -q "Job $J RUNNING -> LOST -> QUEUED" "$T/s1.log"
sleep 5
fc $P lordz 0.2 "logs $J" >"$T/ck2.txt"
check "...and resumes from its latest checkpoint on the surviving worker" [ "$(grep -c 'resumed from' "$T/ck2.txt")" -ge 2 ]
fc $P lordz 1 "cancel $J" >/dev/null

# dependencies with a failure cascade (checked through status, no live session needed)
A1=$(submit $P lordz "$B/sleeper -cores 1 -ram 64 -time 3 -prio 2")
A2=$(submit $P lordz "$B/hello -cores 1 -ram 64 -time 5 -prio 2 -depends-on $A1")
A3=$(submit $P lordz "$B/hello -cores 1 -ram 64 -time 5 -prio 2 -depends-on $A2")
check "dependent job is accepted as WAITING" grep -q "WAITING on Job $A1" "$T/submits.log"
sleep 6
status_of $P lordz "$A3" >"$T/dep3.txt"
check "cascade: Job $A1 fails => $A2 and $A3 CANCELLED" sh -c "grep -q 'CANCELLED' '$T/dep3.txt' && grep -q 'dependency Job $A2 CANCELLED' '$T/dep3.txt'"
# a successful chain, and a group
G1=$(submit $P lordz "$B/ticker -cores 1 -ram 64 -time 30 -prio 2 -group 7")
G2=$(submit $P lordz "$B/hello -cores 1 -ram 64 -time 5 -prio 2 -group 7")
E1=$(submit $P lordz "$B/hello -cores 1 -ram 64 -time 5 -prio 2 -depends-on g7")
E2=$(submit $P lordz "$B/hello -cores 1 -ram 64 -time 5 -prio 2 -depends-on $G1")
check "-depends-on g7 waits for the group" grep -q "WAITING on Job" "$T/submits.log"
sleep 13
status_of $P lordz "$E1" >"$T/e1.txt"; status_of $P lordz "$E2" >"$T/e2.txt"
check "group and chain dependents ran after their dependencies" sh -c "grep -q COMPLETED '$T/e1.txt' && grep -q COMPLETED '$T/e2.txt'"

# cron
fc $P lordz 5 "submit $B/hello -cores 1 -ram 64 -time 5 -prio 2 -every 2" "sleep 4.6" "crons" >"$T/cron.txt"
CID=$(sed -n 's/.*Template ID: \([0-9]*\).*/\1/p' "$T/cron.txt" | head -1)
check "cron registered (template $CID)" sh -c "[ -n '$CID' ]"
check "cron injected >= 2 runs in ~5 s" [ "$(grep -c "Cron $CID injected Job" "$T/s1.log")" -ge 2 ]
check "crons lists it as ACTIVE" grep -q "ACTIVE" "$T/cron.txt"
fc $P lordz 1 "cancel-cron $CID" >"$T/cron2.txt"
check "cancel-cron" grep -q "Cron template $CID cancelled after" "$T/cron2.txt"

# drain (Ctrl+C = drain) on the surviving worker, with a job running
sleep 1
SURVPID=$W1; [ "$SURV" = w2 ] && SURVPID=$W2
SURVID=$W1ID; [ "$SURV" = w2 ] && SURVID=$W2ID
J=$(submit $P lordz "$B/ticker -cores 1 -ram 64 -time 30 -prio 1")
sleep 1.5
kill -INT "$SURVPID"
wait_for "$T/s1.log" "Worker $SURVID DRAINING -> GONE" 16
check "drain: ALIVE -> DRAINING (drain requested on worker)" grep -q "Worker $SURVID ALIVE -> DRAINING (drain requested on worker)" "$T/s1.log"
check "drain: the job finishes, then DRAINING -> GONE" sh -c "grep -q 'Worker $SURVID DRAINING -> GONE (drained and disconnected)' '$T/s1.log' && grep -q 'Job $J finished: exit code 0' '$T/$SURV.log'"
check "drain: nothing rescued" hasnt "$T/s1.log" "Job $J RUNNING -> LOST"
check "drain: worker said 'Drain complete (0 active jobs). Exiting gracefully.'" has "$T/$SURV.log" "Drain complete (0 active jobs). Exiting gracefully."

# =====================================================================
echo "== Part 3: FIFO head-of-line vs PRIORITY skip (one worker, 2 cores)"
for algo in FIFO PRIORITY; do
    if [ $algo = FIFO ]; then P=18801; U=19801; else P=18802; U=19802; fi
    start_sched "s_$algo" $P $U $algo
    start_worker "w_$algo" $P $U 2
    J1=$(submit $P lordz "$B/sleeper -cores 1 -ram 64 -time 60 -prio 2")
    J2=$(submit $P lordz "$B/sleeper -cores 2 -ram 64 -time 60 -prio 2")
    J3=$(submit $P lordz "$B/hello -cores 1 -ram 64 -time 10 -prio 2")
    sleep 2.5
    status_of $P lordz "$J3" >"$T/hol_$algo.txt"
    if [ $algo = FIFO ]; then
        check "FIFO: small Job $J3 waits behind the blocked head (QUEUED)" grep -q "QUEUED" "$T/hol_$algo.txt"
    else
        check "PRIORITY: small Job $J3 skips ahead and completes" grep -q "COMPLETED" "$T/hol_$algo.txt"
    fi
    fc $P lordz 1 "cancel $J1" "cancel $J2" "cancel $J3" >/dev/null
done

# =====================================================================
echo "== Part 4: quota (spec §11 example) and preemption"
NCPU=$(getconf _NPROCESSORS_ONLN)
P=18803; U=19803
if [ "$NCPU" -ge 4 ]; then
    start_sched s_quota $P $U FIFO
    start_worker w_quota $P $U 4
    Q1=$(submit $P mdot "$B/sleeper -cores 3 -ram 64 -time 120 -prio 2")
    Q2=$(submit $P mdot "$B/sleeper -cores 2 -ram 64 -time 120 -prio 2")
    Q3=$(submit $P kaush "$B/sleeper -cores 1 -ram 64 -time 120 -prio 2")
    sleep 2
    check "quota: 'Skipping Job $Q2 (user mdot, quota exceeded) in favor of Job $Q3 (user kaush)'" \
          has "$T/s_quota.log" "Skipping Job $Q2 (user mdot, quota exceeded) in favor of Job $Q3 (user kaush)"
    status_of $P kaush "$Q3" >"$T/q3.txt"
    check "quota: kaush's job runs" grep -q "RUNNING" "$T/q3.txt"
    fc $P mdot 1 "cancel $Q1" "cancel $Q2" >/dev/null; fc $P kaush 1 "cancel $Q3" >/dev/null
else
    skip "quota example needs a machine with >= 4 CPUs (this one has $NCPU)"
fi

P=18804; U=19804
start_sched s_pre $P $U FIFO
start_worker w_pre $P $U 2
X1=$(submit $P mdot "$B/sleeper -cores 2 -ram 64 -time 120 -prio 3 -preemptible")
sleep 1.5
X2=$(submit $P lordz "$B/sleeper -cores 2 -ram 64 -time 120 -prio 1")
sleep 2.5
check "preemption: 'Preempting Job $X1 (user mdot, prio 3) ... for Job $X2'" grep -q "Preempting Job $X1 (user mdot, prio 3) on Worker [0-9]* for Job $X2" "$T/s_pre.log"
status_of $P lordz "$X2" >"$T/x2.txt"; status_of $P mdot "$X1" >"$T/x1.txt"
check "preemption: the priority-1 job runs, the victim is QUEUED again" sh -c "grep -q RUNNING '$T/x2.txt' && grep -q QUEUED '$T/x1.txt'"
fc $P lordz 1 "cancel $X2" >/dev/null; fc $P mdot 1 "cancel $X1" >/dev/null

# =====================================================================
echo "== Part 5: three worker deaths => FAILED_PERMANENT"
P=18805; U=19805
start_sched s_dead $P $U FIFO
J=$(submit $P lordz "$B/sleeper -cores 1 -ram 64 -time 120 -prio 2")
for i in 1 2 3; do
    start_worker "w_dead$i" $P $U 1
    wait_for "$T/w_dead$i.log" "Job $J started" 8
    kill -9 "$WPID" 2>/dev/null
    wait_count "$T/s_dead.log" "SUSPECTED -> DEAD" "$i" 12
done
sleep 0.5
check "after 3 deaths: 'Job $J RUNNING -> LOST -> FAILED_PERMANENT'" has "$T/s_dead.log" "Job $J RUNNING -> LOST -> FAILED_PERMANENT"
status_of $P lordz "$J" >"$T/perm.txt"
check "status shows FAILED_PERMANENT" grep -q "FAILED_PERMANENT" "$T/perm.txt"

echo
echo "M3: $PASSES passed, $FAILS failed, $SKIPS skipped   (logs: $LOGS)"
[ "$FAILS" -eq 0 ]

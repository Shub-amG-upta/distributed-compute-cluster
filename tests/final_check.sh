#!/usr/bin/env bash
# Full pre-submission check of the whole project (all three tracks), on `main`
# after Merge M3. Run from anywhere as your NORMAL user (it asks for sudo itself
# for the last phase):
#
#   bash tests/final_check.sh            (~12 min)
#   bash tests/final_check.sh --no-sudo  (skip the root-only phase)
#
# Order matters:
#   1. preflight (branch, all Day 6-7 work present, ports free, no root-owned leftovers)
#   2. build + every unit test (make test)
#   3. Track A e2e (a2..a7) and Track C e2e (c1..c7) as a normal user
#      (Track A's scripts must NOT run under sudo: they leave root-owned /tmp files)
#   4. live integration: real scheduler + workers + client (tests/e2e/m3_integration.sh)
#   5. sudo phase: sandbox unit test, C2/C3/C7 e2e as root, write_probe via the real scheduler
# Every step runs even if an earlier one failed. Full logs: /tmp/osn_final/.
# Ends with a table and "READY FOR SUBMISSION" or "NOT READY"; exit 0/1.

cd "$(dirname "$0")/.." || exit 1
ROOT=$PWD
NO_SUDO=0; [ "$1" = "--no-sudo" ] && NO_SUDO=1
L=/tmp/osn_final
rm -rf "$L" 2>/dev/null; mkdir -p "$L"
SUMMARY="$L/summary.txt"; : >"$SUMMARY"
NFAIL=0
T0=$(date +%s)

bar() { echo; echo "================================================================"; echo "  $*"; echo "================================================================"; }
# run_step <name> <command...>: run, save the full log, show the key lines, record PASS/FAIL
run_step() {
    local name=$1; shift
    local log="$L/$(echo "$name" | tr ' /' '__').log"
    local s; s=$(date +%s)
    echo; echo "--- $name"
    "$@" >"$log" 2>&1
    local rc=$?
    local d=$(( $(date +%s) - s ))
    # the lines that matter: failures, skips and summary lines
    grep -E "^(FAIL|SKIP)|FAIL |passed|ALL PASS|FAILED|ALL TESTS PASSED|^Error|error:|No such file" "$log" | grep -vE "^PASS" | tail -25
    if [ $rc -eq 0 ]; then
        printf "PASS  %-46s %4ss\n" "$name" "$d" | tee -a "$SUMMARY"
    else
        printf "FAIL  %-46s %4ss   (log: %s)\n" "$name" "$d" "$log" | tee -a "$SUMMARY"
        NFAIL=$((NFAIL + 1))
    fi
}
note() { printf "%-5s %s\n" "$1" "$2" | tee -a "$SUMMARY"; [ "$1" = FAIL ] && NFAIL=$((NFAIL + 1)); return 0; }

# =====================================================================
bar "1. Preflight"
BR=$(git rev-parse --abbrev-ref HEAD 2>/dev/null)
echo "branch: $BR   commit: $(git log --oneline -1 2>/dev/null)"
[ "$BR" = main ] && note PASS "on branch main" || note WARN "on branch '$BR', not main (fine for a dry run; submit from main)"
[ -z "$(git status --porcelain --untracked-files=no 2>/dev/null)" ] && note PASS "no uncommitted changes to tracked files" \
    || note WARN "uncommitted changes to tracked files (git status)"
for t in python3 make cc git; do command -v $t >/dev/null || note FAIL "'$t' not installed"; done

missing=""
for f in src/scheduler/transfer.c src/scheduler/deps.c src/scheduler/cron.c tests/e2e/a6_transfer.sh tests/e2e/a7_deps_cron.sh \
         src/scheduler/quota.c src/scheduler/preempt.c src/worker/cache.c src/worker/ckpt.c tests/e2e/c6_cache.sh tests/e2e/c7_ckpt.sh \
         common/discovery.c tools/discover_probe.c tests/fakes/fake_client.py tests/fakes/fake_scheduler.py; do
    [ -e "$f" ] || missing="$missing $f"
done
[ -z "$missing" ] && note PASS "all Day 6-7 files of A, B and C are present" || note FAIL "missing files:$missing"
grep -q "plan_better" src/scheduler/preempt.c 2>/dev/null && note PASS "Track B fix 'preempt lowest-priority victims' is applied" \
    || note FAIL "Track B's last fix (plan_better in preempt.c) is NOT applied: ask Track B"
grep -q "cpu_load = 0" src/scheduler/fault.c 2>/dev/null && note PASS "Track B fix 'clear dead worker CPU' is applied" \
    || note FAIL "Track B's last fix (cpu_load = 0 in fault.c) is NOT applied: ask Track B"
grep -q "MSG_W_CHECKPOINT" src/worker/ckpt.c 2>/dev/null && note PASS "Track C checkpoints (C7) are real, not the stub" \
    || note FAIL "src/worker/ckpt.c is still the stub: track-c Day 7 not merged"

# ports used by the test scripts must be free (a leftover scheduler/worker from a demo blocks them)
PORTS_TCP="18080 18081 18084 18085 18086 18087 18089 18500 18501 18510 18520 18530 18540 18541 18560 18570 18800 18801 18802 18803 18804 18805"
PORTS_UDP="19090 19091 19094 19095 19096 19097 19099 19998 19999 19500 19501 19510 19520 19530 19540 19541 19560 19570 20500 20540 19800 19801 19802 19803 19804 19805"
BUSY=$(python3 - "$PORTS_TCP" "$PORTS_UDP" <<'PYEOF'
import socket, sys
busy = []
for kind, ports in (("tcp", sys.argv[1]), ("udp", sys.argv[2])):
    for p in ports.split():
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM if kind == "tcp" else socket.SOCK_DGRAM)
        try:
            s.bind(("0.0.0.0", int(p)))
        except OSError:
            busy.append(kind + "/" + p)
        finally:
            s.close()
print(" ".join(busy))
PYEOF
)
[ -z "$BUSY" ] && note PASS "all test ports are free" || note FAIL "ports in use: $BUSY (stop leftover ./scheduler, ./worker or test scripts)"
RUNNING=$(pgrep -fl "^\./(scheduler|worker)|fake_(scheduler|worker|client)\.py" 2>/dev/null)
[ -z "$RUNNING" ] && note PASS "no leftover scheduler/worker/fake processes" \
    || { note WARN "leftover processes (stop them if tests fail):"; echo "$RUNNING" | sed 's/^/        /'; }

# root-owned leftovers in /tmp break the normal-user runs (Track A's warning)
ROOTJUNK=""
for p in /tmp/osn_testbin /tmp/a6_realcache /tmp/fake_worker_* /tmp/osn_job_*; do
    [ -e "$p" ] || continue
    [ -n "$(find "$p" ! -user "$(id -u)" -print -quit 2>/dev/null)" ] && ROOTJUNK="$ROOTJUNK $p"
done
if [ -n "$ROOTJUNK" ]; then
    echo "Removing root-owned leftovers (needs sudo):$ROOTJUNK"
    sudo rm -rf $ROOTJUNK && note PASS "removed root-owned /tmp leftovers" || note FAIL "could not remove:$ROOTJUNK"
else
    note PASS "no root-owned leftovers in /tmp"
fi

# =====================================================================
bar "2. Build and unit tests (all tracks)"
run_step "make clean && make" sh -c "make clean && make"
for b in scheduler worker client tools/discover_probe tools/discover_responder; do
    [ -x "$b" ] && note PASS "built ./$b" || note FAIL "./$b was not built"
done
run_step "make progs" make progs
run_step "make test (every unit test)" make test

# =====================================================================
bar "3. End-to-end tests as a normal user"
for t in a2_smoke a3_sessions a4_client a5_follow a6_transfer a7_deps_cron; do
    if [ -f "tests/e2e/$t.sh" ]; then run_step "Track A: $t" bash "tests/e2e/$t.sh"; else note FAIL "tests/e2e/$t.sh missing"; fi
done
for t in c1_register c2_launch c3_jobs c4_telemetry_kill c5_drain c6_cache c7_ckpt; do
    if [ -f "tests/e2e/$t.sh" ]; then run_step "Track C: $t" bash "tests/e2e/$t.sh"; else note FAIL "tests/e2e/$t.sh missing"; fi
done
[ -f tests/e2e/m1.sh ] && run_step "m1.sh" bash tests/e2e/m1.sh

# =====================================================================
bar "4. Live integration: real scheduler + workers + client (M1-M3 checklists)"
run_step "M3 integration" bash tests/e2e/m3_integration.sh

# =====================================================================
if [ $NO_SUDO -eq 1 ]; then
    note SKIP "sudo phase (--no-sudo)"
else
    bar "5. Root phase (sudo): privilege drop, sandbox, jobs as nobody"
    echo "(asks for your password once)"
    if sudo -v; then
        run_step "sudo: test_sandbox (privilege checks)" sudo ./tests/unit/test_sandbox
        run_step "sudo: c2_launch (jobs as nobody)" sudo bash tests/e2e/c2_launch.sh
        run_step "sudo: c3_jobs" sudo bash tests/e2e/c3_jobs.sh
        run_step "sudo: c7_ckpt (placed files owned by nobody)" sudo bash tests/e2e/c7_ckpt.sh
        # write_probe through the REAL scheduler with a root worker (M1 checklist item 7)
        wp() {
            local d; d=$(mktemp -d /tmp/osn_wp.XXXXXX); chmod 755 "$d"
            ./scheduler 18806 FIFO -discovery-port 19806 >"$d/s.log" 2>&1 & local sp=$!
            sleep 1
            sudo env OSN_CACHE_DIR="$d/cache" ./worker 127.0.0.1 18806 -cores 1 -ram 512 -discovery-port 19806 </dev/null >"$d/w.log" 2>&1 &
            local i=0; while [ $i -lt 80 ] && ! grep -q "Registered successfully" "$d/w.log"; do sleep 0.1; i=$((i + 1)); done
            python3 tests/fakes/fake_client.py --port 18806 --user lordz --wait 4 "submit $ROOT/tests/bin/write_probe -cores 1 -ram 64 -time 5 -prio 1" >"$d/c.txt" 2>&1
            python3 tests/fakes/fake_client.py --port 18806 --user lordz --wait 0.3 "logs 1" >>"$d/c.txt" 2>&1
            cat "$d/c.txt"; echo "--- worker:"; cat "$d/w.log"
            sudo pkill -f "worker 127.0.0.1 18806" ; kill "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
            local ok=1
            grep -q "/etc/osn_probe: Permission denied" "$d/c.txt" || { echo "FAIL  write_probe could write /etc"; ok=0; }
            grep -q "osn_probe_in_job_dir: OK" "$d/c.txt" || { echo "FAIL  write_probe could not write its own dir"; ok=0; }
            sudo rm -rf "$d" /tmp/osn_job_1
            [ $ok -eq 1 ] && echo "write_probe: ALL PASS"
            [ $ok -eq 1 ]
        }
        run_step "sudo: write_probe via the real scheduler" wp
        # anything root-owned left behind would break a later normal-user run
        sudo rm -rf /tmp/osn_job_* 2>/dev/null
    else
        note FAIL "sudo not available: privilege checks not run (spec 5A, 30 marks)"
    fi
fi

# =====================================================================
bar "Summary   ($(( ($(date +%s) - T0) / 60 )) min)"
cat "$SUMMARY"
echo
echo "Not testable automatically - do by hand before submitting:"
echo "  - two laptops on a phone hotspot: ./scheduler 8080 FIFO on laptop 1;"
echo "    on laptop 2: ./worker -cores 2 -ram 1024  and  ./client -user lordz  (both find it by discovery)"
echo
if [ $NFAIL -eq 0 ]; then
    echo "READY FOR SUBMISSION: everything above passed.   (full logs: $L)"
    exit 0
fi
echo "NOT READY: $NFAIL item(s) failed. Send the failing log files from $L."
exit 1

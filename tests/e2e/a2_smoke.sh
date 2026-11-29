#!/usr/bin/env bash
# A2 smoke test: scheduler event loop, startup lines, worker registration,
# discovery, garbage input, many idle connections, clean shutdown.
#
#   bash tests/e2e/a2_smoke.sh
#
# Runs against whatever brain ./scheduler links (the stub on track-a before M1).
set -u
cd "$(dirname "$0")/../.." || exit 1

TCP=18080
UDP=19090
LOG=/tmp/a2_sched.log
FAKES=tests/fakes
FAILS=0
PIDS=()

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }

cleanup() {
    for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

# wait_for <file> <fixed string> [seconds]
wait_for() {
    local f=$1 s=$2 t=${3:-5} i=0
    while [ $i -lt $((t * 10)) ]; do
        grep -qF -- "$s" "$f" 2>/dev/null && return 0
        sleep 0.1; i=$((i + 1))
    done
    return 1
}

# lines_in_order <file> <line1> <line2> ...: each string appears, in this order
lines_in_order() {
    local f=$1; shift
    local last=0 n
    for s in "$@"; do
        n=$(grep -nF -- "$s" "$f" | head -1 | cut -d: -f1)
        [ -n "$n" ] && [ "$n" -gt "$last" ] || return 1
        last=$n
    done
}

alive() { kill -0 "$1" 2>/dev/null; }

echo "== building"
make -s >/dev/null || { echo "FAIL  build"; exit 1; }
pass "build"

# ---------------------------------------------------------------- usage errors
./scheduler 8080 BOGUS >/dev/null 2>/tmp/a2_usage.txt; rc=$?
check "bad algorithm -> exit 1 with usage" \
    bash -c "[ $rc -eq 1 ] && grep -qF 'Usage: ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <port>]' /tmp/a2_usage.txt"
./scheduler 0 FIFO >/dev/null 2>&1; rc=$?
check "port 0 -> exit 1" [ $rc -eq 1 ]

# ---------------------------------------------------------------- startup
./scheduler $TCP FIFO -discovery-port $UDP >"$LOG" 2>&1 &
SCHED=$!; PIDS+=("$SCHED")
wait_for "$LOG" "Listening for incoming connections..." 5
check "3 startup lines, in order, with [HH:MM:SS] [SCHEDULER]" lines_in_order "$LOG" \
    "] [SCHEDULER] Started on port $TCP. Algorithm: FIFO" \
    "] [SCHEDULER] Discovery responder listening on UDP port $UDP." \
    "] [SCHEDULER] Listening for incoming connections..."

# ---------------------------------------------------------------- workers
python3 $FAKES/fake_worker.py --port $TCP --cores 4 --ram 2048 >/tmp/a2_w1.log 2>&1 &
W1=$!; PIDS+=("$W1")
wait_for "$LOG" "Worker 1001 connected" 8
python3 $FAKES/fake_worker.py --port $TCP --cores 8 --ram 4096 --gpus 1 >/tmp/a2_w2.log 2>&1 &
W2=$!; PIDS+=("$W2")
wait_for "$LOG" "Worker 1002 connected" 8
check "Worker 1001 connected (4 cores)" grep -qF "Worker 1001 connected. Cores: 4, RAM: 2048MB, GPU: 0" "$LOG"
check "Worker 1002 connected (8 cores)" grep -qF "Worker 1002 connected. Cores: 8, RAM: 4096MB, GPU: 1" "$LOG"
check "fake worker got its id" wait_for /tmp/a2_w1.log "registered as worker 1001" 5

# ---------------------------------------------------------------- discovery
out=$(tools/discover_probe -discovery-port $UDP)
check "discover_probe finds TCP port $TCP ($out)" bash -c "echo '$out' | grep -qE '^found .*:$TCP in '"
check "scheduler logged the discovery request" grep -qF -- "-> replied with TCP port $TCP" "$LOG"

# ---------------------------------------------------------------- client login (minimal A2 sessions)
hello=$(python3 - "$TCP" <<'EOF'
import socket, sys
sys.path.insert(0, "tests/fakes")
import osnwire as ow
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=3)
ow.send(s, ow.MSG_C_HELLO, {"username": "smoke"})
t, m = ow.recv(s)
ow.send(s, ow.MSG_C_NODES)
t2, m2 = ow.recv(s)
print(m["ok"], m["message"], "|", ow.type_name(t2), m2["status"], m2["text"].decode().splitlines()[0])
EOF
)
check "C_HELLO -> S_HELLO_ACK ok, then C_NODES -> S_REPLY ($hello)" \
    bash -c "echo '$hello' | grep -qE '^1 Logged in as smoke\. \| S_REPLY [01] '"
check "scheduler logged the client login" grep -qF "Client 'smoke' logged in from 127.0.0.1:" "$LOG"

# ---------------------------------------------------------------- garbage
python3 - "$TCP" <<'EOF'
import socket, sys, time
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=3)
s.sendall(b"GARBAGEGARBAGE!!")
time.sleep(0.3)
s.close()
EOF
check "garbage -> protocol error logged" wait_for "$LOG" "Protocol error from 127.0.0.1:" 5
check "scheduler alive after garbage" alive "$SCHED"

# ---------------------------------------------------------------- worker disconnect
kill "$W1" 2>/dev/null; wait "$W1" 2>/dev/null
check "worker close logged, scheduler stays up" wait_for "$LOG" "Worker 1001 connection closed" 5
check "scheduler alive after worker left" alive "$SCHED"

# ---------------------------------------------------------------- 300 idle connections
rm -f /tmp/a2_idle_ready
python3 - "$TCP" <<'EOF' &
import socket, sys, time, os
socks = [socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=3) for _ in range(300)]
open("/tmp/a2_idle_ready", "w").write("%d\n" % len(socks))
time.sleep(15)
EOF
IDLE=$!; PIDS+=("$IDLE")
i=0; while [ ! -s /tmp/a2_idle_ready ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
check "300 idle connections opened" bash -c "[ \"\$(cat /tmp/a2_idle_ready 2>/dev/null)\" = 300 ]"
out=$(tools/discover_probe -discovery-port $UDP)
ms=$(echo "$out" | sed -n 's/^found .* in \([0-9]*\) ms$/\1/p')
check "discovery still fast with 300 idle conns ($out)" bash -c "[ -n '$ms' ] && [ '$ms' -lt 500 ]"
rtt=$(python3 - "$TCP" <<'EOF'
import socket, sys, time
sys.path.insert(0, "tests/fakes")
import osnwire as ow
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=3)
t0 = time.monotonic()
ow.send(s, ow.MSG_C_HELLO, {"username": "rtt"})
t, m = ow.recv(s)
print(int((time.monotonic() - t0) * 1000) if t == ow.MSG_S_HELLO_ACK else 99999)
EOF
)
check "login round-trip with 300 idle conns: ${rtt} ms < 200" bash -c "[ '$rtt' -lt 200 ]"
kill "$IDLE" 2>/dev/null; wait "$IDLE" 2>/dev/null
check "scheduler alive after idle conns closed" alive "$SCHED"

# ---------------------------------------------------------------- shutdown
kill -TERM "$SCHED"; wait "$SCHED"; rc=$?
check "SIGTERM -> 'Shutting down.' and exit 0" bash -c "[ $rc -eq 0 ] && grep -qF 'Shutting down.' '$LOG'"

echo
if [ $FAILS -eq 0 ]; then echo "A2 SMOKE: ALL PASS"; exit 0; fi
echo "A2 SMOKE: $FAILS FAILED (scheduler log: $LOG)"
echo "---- last 30 lines of $LOG"; tail -30 "$LOG"
exit 1

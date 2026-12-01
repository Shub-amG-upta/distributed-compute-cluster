#!/usr/bin/env bash
# A5 end-to-end test: live log streaming (`logs -f`, spec §6).
#
#   bash tests/e2e/a5_follow.sh        (~45 s; needs python3)
#
# Scheduler (Track B's brain after M1, the stub before) + fake workers; if the
# real ./worker is built, also follows a real `ticker` job. Ports 18085/19095.
set -u
cd "$(dirname "$0")/../.." || exit 1

TCP=18085
UDP=19095
LOG=/tmp/a5_sched.log
FAILS=0
PIDS=()
WORKER=""

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
skip() { echo "SKIP  $*"; }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
has() { grep -qF -- "$2" "$1"; }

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

# Replace the current worker with a new fake worker started with these options.
NWORKERS=0
use_fake_worker() {
    [ -n "$WORKER" ] && { kill "$WORKER" 2>/dev/null; wait "$WORKER" 2>/dev/null; }
    NWORKERS=$((NWORKERS + 1))
    python3 tests/fakes/fake_worker.py --port $TCP --cores 4 --ram 4096 "$@" >/tmp/a5_w$NWORKERS.log 2>&1 &
    WORKER=$!; PIDS+=("$WORKER")
    wait_for "$LOG" "Worker $((1000 + NWORKERS)) connected" 8
}

# One Python helper with several modes; prints key=value lines.
read -r -d '' PY <<'EOF'
import os, socket, sys, time
sys.path.insert(0, "tests/fakes")
import osnwire as ow
from fake_worker import make_output

mode, port = sys.argv[1], int(sys.argv[2])

def conn(user, rcvbuf=None):
    s = socket.socket()
    if rcvbuf:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)   # before connect: small window
    s.settimeout(30)
    s.connect(("127.0.0.1", port))
    ow.send(s, ow.MSG_C_HELLO, {"username": user})
    t, m = ow.recv(s)
    assert m["ok"] == 1
    return s

def recv_skip_events(s):
    while True:
        t, m = ow.recv(s)
        if t != ow.MSG_S_EVENT:
            return t, m

def submit(s, path="hello"):
    ow.send(s, ow.MSG_C_SUBMIT, {"path": path, "cores": 1, "ram_mb": 64, "time_s": 60, "prio": 1})
    t, m = recv_skip_events(s)
    assert m["status"] == ow.REPLY_OK, m
    return m["value"]

def logs(s, jid, follow):
    ow.send(s, ow.MSG_C_LOGS, {"job_id": jid, "follow": follow})
    t, m = recv_skip_events(s)
    assert t == ow.MSG_S_REPLY and m["status"] == ow.REPLY_OK, m

def collect(s, until_footer=True):
    """read S_LOG_DATA until S_LOG_END -> (bytes, [arrival times], footer, frames after footer)"""
    data, stamps = b"", []
    while True:
        t, m = recv_skip_events(s)
        if t == ow.MSG_S_LOG_DATA:
            data += m["data"]
            stamps.append(time.monotonic())
        elif t == ow.MSG_S_LOG_END:
            return data, stamps, m["footer"]

def spread(stamps, gap=0.4):
    """number of arrival times at least `gap` s after the previous counted one"""
    n, last = 0, None
    for t in stamps:
        if last is None or t - last >= gap:
            n, last = n + 1, t
    return n

def say(k, v):
    print("%s=%s" % (k, v), flush=True)

if mode == "follow":                       # worker: --job-seconds 4 --output-bytes 3000
    a, b = conn("lordz"), conn("kg")
    jid = submit(a)
    logs(a, jid, 1)
    logs(b, jid, 1)
    t0 = time.monotonic()
    da, sa, fa = collect(a)
    db, sb, fb = collect(b)
    want = make_output(jid, 3000)
    say("jid", jid)
    say("spread_arrivals", spread(sa) >= 3)
    say("took_seconds", round(time.monotonic() - t0, 1))
    say("footer_last", fa == "-- Job %d finished --" % jid)
    say("follower1_complete", da == want)
    say("follower2_complete", db == want)
    # after completion
    logs(a, jid, 0)
    d, _, f = collect(a)
    say("plain_logs_after", d == want and f == "")
    t1 = time.monotonic()
    logs(a, jid, 1)
    d, _, f = collect(a)
    say("follow_finished_immediate", d == want and f == "-- Job %d finished --" % jid
        and time.monotonic() - t1 < 1.0)
    # C_LOGS_STOP mid-follow
    j2 = submit(a)
    logs(a, j2, 1)
    while True:
        t, m = recv_skip_events(a)
        if t == ow.MSG_S_LOG_DATA and m["data"]:
            break
    ow.send(a, ow.MSG_C_LOGS_STOP, {"job_id": j2})
    while True:
        t, m = recv_skip_events(a)
        if t == ow.MSG_S_LOG_END:
            break
    say("stop_empty_footer", m["footer"] == "")
    ow.send(a, ow.MSG_C_NODES)
    t, m = recv_skip_events(a)
    say("session_works_after_stop", t == ow.MSG_S_REPLY and m["status"] == ow.REPLY_OK)
    a.settimeout(1.5)
    late = 0
    try:
        while True:
            t, m = ow.recv(a)
            if t == ow.MSG_S_LOG_DATA:
                late += 1
    except socket.timeout:
        pass
    say("no_data_after_stop", late == 0)
    # follower that disconnects mid-follow
    c = conn("gone")
    j3 = submit(c)
    logs(c, j3, 1)
    c.close()
    say("ok", True)

elif mode == "ring":                        # worker: --job-seconds 1 --output-bytes 200000
    a = conn("lordz")
    jid = submit(a)
    logs(a, jid, 1)
    d, _, f = collect(a)                    # wait for the job to finish
    logs(a, jid, 0)
    d, _, f = collect(a)
    want = make_output(jid, 200000)
    say("follow_got_all_200000", True)
    say("plain_logs_last_65536", len(d) == 65536 and d == want[-65536:])

elif mode == "slow":                        # worker: --job-seconds 6 --output-bytes 30000000
    slow = conn("slowpoke", rcvbuf=32 * 1024)
    a = conn("lordz")
    jid = submit(a)
    logs(slow, jid, 1)
    time.sleep(3.0)                         # stop reading while ~15 MB is produced
    t0 = time.monotonic()
    ow.send(a, ow.MSG_C_NODES)
    recv_skip_events(a)
    say("nodes_rtt_ms_ok", (time.monotonic() - t0) * 1000 < 300)
    d, _, f = collect(slow)
    say("notice_sent", b"[osn] some output was skipped because this client was reading too slowly" in d)
    say("got_less_than_all", len(d) < 30000000)
    say("footer_after_skip", f == "-- Job %d finished --" % jid)

elif mode == "ticker":                      # real worker, real ticker program
    a = conn("lordz")
    jid = submit(a, "ticker")
    logs(a, jid, 1)
    d, sa, f = collect(a)
    lines = d.decode(errors="replace").split("\n")
    say("all_ticks", all(("tick %d" % i) in lines for i in range(1, 21)))
    say("spread_arrivals", spread(sa) >= 3)
    say("footer_last", f == "-- Job %d finished --" % jid)
EOF

check_keys() {   # check_keys <file> <prefix> key...
    local f=$1 pre=$2; shift 2
    for k in "$@"; do check "$pre: $k" has "$f" "$k=True"; done
}

echo "== building"
make -s >/dev/null || { echo "FAIL  build"; exit 1; }
pass "build"

./scheduler $TCP FIFO -discovery-port $UDP >"$LOG" 2>&1 &
SCHED=$!; PIDS+=("$SCHED")
wait_for "$LOG" "Listening for incoming connections..." 5

# ---------------------------------------------------------------- live follow, two followers, stop
use_fake_worker --job-seconds 4 --output-bytes 3000
python3 -c "$PY" follow $TCP >/tmp/a5_follow.txt 2>&1
check_keys /tmp/a5_follow.txt follow spread_arrivals footer_last follower1_complete follower2_complete \
    plain_logs_after follow_finished_immediate stop_empty_footer session_works_after_stop no_data_after_stop
check "scheduler logged the follow" has "$LOG" "Client 'lordz' following Job 1 logs"
check "scheduler alive after a follower vanished" kill -0 "$SCHED"

# ---------------------------------------------------------------- 64 KB ring
use_fake_worker --job-seconds 1 --output-bytes 200000
python3 -c "$PY" ring $TCP >/tmp/a5_ring.txt 2>&1
check_keys /tmp/a5_ring.txt ring follow_got_all_200000 plain_logs_last_65536

# ---------------------------------------------------------------- backpressure
use_fake_worker --job-seconds 6 --output-bytes 30000000
python3 -c "$PY" slow $TCP >/tmp/a5_slow.txt 2>&1
check_keys /tmp/a5_slow.txt backpressure nodes_rtt_ms_ok notice_sent got_less_than_all footer_after_skip
check "scheduler alive after a slow follower" kill -0 "$SCHED"

# ---------------------------------------------------------------- the real client: logs -f + Ctrl+C
use_fake_worker --job-seconds 4 --output-bytes 4000
python3 - "$TCP" "$UDP" >/tmp/a5_pty.txt 2>&1 <<'EOF'
import os, pty, select, sys, time
tcp, udp = sys.argv[1], sys.argv[2]
pid, fd = pty.fork()
if pid == 0:
    os.execv("./client", ["./client", "127.0.0.1", tcp, "-user", "lordz", "-discovery-port", udp])
buf = b""
def pump(t):
    global buf
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                d = os.read(fd, 4096)
            except OSError:
                return
            if not d:
                return
            buf += d
def until(pat, t=6):
    end = time.time() + t
    while pat not in buf and time.time() < end:
        pump(0.1)
    return pat in buf
res = {}
until(b"client> ")
os.write(fd, b"submit hello -cores 1 -ram 64 -time 30 -prio 1\n")
until(b"Job ID assigned: ")
jid = buf.split(b"Job ID assigned: ")[1].split()[0]
os.write(fd, b"logs " + jid + b" -f\n")
res["streams"] = until(b"fake job " + jid + b" line", 4)
pump(0.5)
n_prompts = buf.count(b"client> ")
os.write(fd, b"\x03")
pump(0.8)
res["ctrl_c_back_to_prompt"] = buf.count(b"client> ") == n_prompts + 1 and buf.rstrip().endswith(b"client>")
res["ctrl_c_client_alive"] = os.waitpid(pid, os.WNOHANG) == (0, 0)
res["ctrl_c_no_footer"] = b"finished --" not in buf
os.write(fd, b"logs " + jid + b" -f\n")
res["refollow_until_footer"] = until(b"-- Job " + jid + b" finished --", 8)
pump(0.3)
res["prompt_after_footer"] = buf.replace(b"\r", b"").split(b"-- Job " + jid + b" finished --")[1].lstrip(b"\n").startswith(b"client> ")
os.write(fd, b"exit\n")
pump(0.5)
for k, v in res.items():
    print("%s=%s" % (k, v))
EOF
check_keys /tmp/a5_pty.txt client streams ctrl_c_back_to_prompt ctrl_c_client_alive ctrl_c_no_footer \
    refollow_until_footer prompt_after_footer

# ---------------------------------------------------------------- real worker + ticker (if built)
if [ -x ./worker ] && make -s testbin >/dev/null 2>&1 && [ -x /tmp/osn_testbin/ticker ]; then
    kill "$WORKER" 2>/dev/null; wait "$WORKER" 2>/dev/null
    env PATH=/tmp/osn_testbin:$PATH ./worker 127.0.0.1 $TCP -cores 2 -ram 1024 -discovery-port $UDP \
        >/tmp/a5_realworker.log 2>&1 &
    WORKER=$!; PIDS+=("$WORKER")
    if wait_for "$LOG" "Worker $((1001 + NWORKERS)) connected" 10; then
        python3 -c "$PY" ticker $TCP >/tmp/a5_ticker.txt 2>&1
        check_keys /tmp/a5_ticker.txt "real ticker" all_ticks spread_arrivals footer_last
    else
        fail "real worker registered"
    fi
else
    skip "real ticker job (./worker or tests/bin/ticker not built)"
fi

check "scheduler alive at the end" kill -0 "$SCHED"

echo
if [ $FAILS -eq 0 ]; then echo "A5 FOLLOW: ALL PASS"; exit 0; fi
echo "A5 FOLLOW: $FAILS FAILED (scheduler log: $LOG; outputs in /tmp/a5_*.txt)"
exit 1

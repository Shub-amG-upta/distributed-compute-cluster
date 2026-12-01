#!/usr/bin/env bash
# A4 end-to-end test for the real ./client program.
#
#   bash tests/e2e/a4_client.sh        (~45 s; needs python3)
#
# Uses ./scheduler (Track B's brain after M1, the stub before) and
# tests/fakes/fake_worker.py. Interactive behaviour (Ctrl+C, events at the
# prompt, Ctrl+D) is driven through a pseudo-terminal, like a real user.
set -u
cd "$(dirname "$0")/../.." || exit 1

TCP=18084
UDP=19094
DEAD_UDP=19099          # nothing answers discovery here
FAKE_TCP=18089          # a "scheduler" that never replies
LOG=/tmp/a4_sched.log
FAILS=0
PIDS=()

pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
check() { local name=$1; shift; if "$@"; then pass "$name"; else fail "$name"; fi; }
has() { grep -qF -- "$2" "$1"; }
hasnt() { ! grep -qF -- "$2" "$1"; }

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

start_scheduler() {   # start_scheduler <logfile>
    ./scheduler $TCP FIFO -discovery-port $UDP >"$1" 2>&1 &
    SCHED=$!; PIDS+=("$SCHED")
    wait_for "$1" "Listening for incoming connections..." 5
}

CLIENT="./client 127.0.0.1 $TCP -discovery-port $UDP"

echo "== building"
make -s >/dev/null && make -s progs >/dev/null || { echo "FAIL  build"; exit 1; }
check "build: ./client exists" test -x ./client

# ---------------------------------------------------------------- usage
./client 127.0.0.1 >/dev/null 2>/tmp/a4_usage.txt; rc=$?
check "ip without port -> usage, exit 1" bash -c "[ $rc -eq 1 ] && grep -qF 'Usage: ./client [<scheduler_ip> <scheduler_port>]' /tmp/a4_usage.txt"
./client 127.0.0.1 99999 >/dev/null 2>&1; rc=$?
check "port 99999 -> exit 1" [ $rc -eq 1 ]
./client not-an-ip 8080 >/dev/null 2>&1; rc=$?
check "bad ip -> exit 1" [ $rc -eq 1 ]

start_scheduler "$LOG"
python3 tests/fakes/fake_worker.py --port $TCP --cores 4 --ram 2048 >/tmp/a4_w1.log 2>&1 &
PIDS+=($!)
check "fake worker registered" wait_for "$LOG" "Worker 1001 connected" 8

# ---------------------------------------------------------------- slow checks, in the background
# (each waits out a 6 s discovery, so they run in parallel with the rest)
printf 'nodes\n' | ./client 127.0.0.1 $TCP -user fb -discovery-port $DEAD_UDP >/tmp/a4_fallback.txt 2>&1 &
FB=$!
./client -user nobody1 -discovery-port $DEAD_UDP </dev/null >/tmp/a4_nosched.txt 2>&1 &
NS=$!
python3 - "$FAKE_TCP" >/dev/null 2>&1 <<'EOF' &
# a scheduler that logs the client in and then never answers anything
import socket, sys, time
sys.path.insert(0, "tests/fakes")
import osnwire as ow
ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
ls.bind(("127.0.0.1", int(sys.argv[1]))); ls.listen(1)
c, _ = ls.accept()
t, m = ow.recv(c)
ow.send(c, ow.MSG_S_HELLO_ACK, {"ok": 1, "message": "Logged in as %s." % m["username"]})
time.sleep(30)
EOF
MUTE=$!; PIDS+=("$MUTE")
sleep 0.3
printf 'nodes\n' | ./client 127.0.0.1 $FAKE_TCP -user slow -discovery-port $DEAD_UDP >/tmp/a4_timeout.txt 2>&1 &
TO=$!

# ---------------------------------------------------------------- piped session (spec §3 flow)
{ printf 'nodes\nsubmit hello -cores 1 -ram 64 -time 5 -prio 1\n'; sleep 2.5; printf 'status 1\nlogs 1\n'; } \
    | $CLIENT -user lordz >/tmp/a4_session.txt 2>&1; rc=$?
check "session: connected line" has /tmp/a4_session.txt "[Client] Connected to Scheduler."
check "session: logged in" has /tmp/a4_session.txt "Logged in as lordz."
check "session: nodes ruler lines" bash -c "grep -qF -- '--- Cluster Status ---' /tmp/a4_session.txt && grep -qxF -- '----------------------' /tmp/a4_session.txt"
check "session: nodes shows worker 1001" has /tmp/a4_session.txt "1001  ALIVE"
check "session: Job ID assigned: 1" has /tmp/a4_session.txt "[Client] Job ID assigned: 1"
check "session: RUNNING event at the prompt" has /tmp/a4_session.txt "[Event] Job 1 RUNNING on Worker 1001."
check "session: COMPLETED event" has /tmp/a4_session.txt "[Event] Job 1 COMPLETED successfully."
check "session: status shows [Job 1]" has /tmp/a4_session.txt "[Job 1] User: lordz"
check "session: logs shows the job output" has /tmp/a4_session.txt "hello from fake job 1"
check "session: EOF -> exit 0" [ $rc -eq 0 ]

# ---------------------------------------------------------------- login
printf 'kg\nnodes\n' | $CLIENT -user 'bad name!' >/tmp/a4_login1.txt 2>&1
check "invalid -user -> message, then prompt" bash -c "grep -qF 'Invalid username' /tmp/a4_login1.txt && grep -qF 'Username: kg' /tmp/a4_login1.txt"
check "... then the typed name logs in" has /tmp/a4_login1.txt "Logged in as kg."
printf 'this-name-is-far-too-long-for-the-limit\n  mdot  \n' | $CLIENT >/tmp/a4_login2.txt 2>&1
check "typed invalid name -> asked again" bash -c "[ \$(grep -cF 'Username:' /tmp/a4_login2.txt) -ge 2 ] && grep -qF 'Invalid username' /tmp/a4_login2.txt"
check "typed name (spaces trimmed) logs in" has /tmp/a4_login2.txt "Logged in as mdot."
check "scheduler saw both logins" bash -c "grep -qF \"Client 'kg' logged in\" '$LOG' && grep -qF \"Client 'mdot' logged in\" '$LOG'"

# ---------------------------------------------------------------- commands and client-side errors
printf 'help\nfrobnicate\nstatus\nsubmit hello -cores 1\nsubmit ./no/such/bin -cores 1 -ram 1 -time 1 -prio 1\nsubmit ./tests/bin/hello -cores 1 -ram 64 -time 5 -prio 2\nstatus 999\nquit\nnodes\n' \
    | $CLIENT -user lordz >/tmp/a4_cmds.txt 2>&1; rc=$?
check "help lists commands" has /tmp/a4_cmds.txt "logs <job_id> [-f]"
check "unknown command" has /tmp/a4_cmds.txt "[Client] Unknown command 'frobnicate'. Type 'help'."
check "status without id -> usage" has /tmp/a4_cmds.txt "[Client] Usage: status <job_id>"
check "submit missing flags -> usage" has /tmp/a4_cmds.txt "[Client] Usage: submit <binary> -cores N -ram MB -time S -prio 1-3"
check "missing relative path -> realpath error" has /tmp/a4_cmds.txt "[Client] Error: ./no/such/bin: No such file or directory"
check "relative path resolved, scheduler accepts it" has /tmp/a4_cmds.txt "[Client] Job ID assigned: 2"
check "scheduler error printed verbatim" has /tmp/a4_cmds.txt "[Client] Error: no such job 999."
check "quit exits before later lines" bash -c "[ $rc -eq 0 ] && ! grep -qF -- '--- Cluster Status ---' /tmp/a4_cmds.txt"

# ---------------------------------------------------------------- interactive, through a pseudo-terminal
python3 - "$TCP" "$UDP" >/tmp/a4_pty.txt 2>&1 <<'EOF'
import os, pty, select, subprocess, sys, time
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
def until(pat, t=5):
    end = time.time() + t
    while pat not in buf and time.time() < end:
        pump(0.1)
    return pat in buf
res = {}
res["prompt"] = until(b"client> ")
os.write(fd, b"sta")                 # half-typed ...
pump(0.3)
os.write(fd, b"\x03")                # ... then Ctrl+C
pump(0.5)
res["ctrl_c_fresh_prompt"] = buf.count(b"client> ") >= 2
res["ctrl_c_alive"] = os.waitpid(pid, os.WNOHANG) == (0, 0)
os.write(fd, b"nodes\n")
res["nodes_after_ctrl_c"] = until(b"--- Cluster Status ---")
res["half_line_discarded"] = b"Unknown command" not in buf
pump(0.3)
n_prompts = buf.count(b"client> ")
# an event arrives while we sit at the prompt (another session of lordz submits)
out = subprocess.run([sys.executable, "tests/fakes/fake_client.py", "--port", tcp, "--user", "lordz",
                      "submit hello -cores 1 -ram 64 -time 5 -prio 1"], capture_output=True).stdout
jid = out.split(b"Job ID assigned: ")[-1].split()[0] if b"Job ID assigned: " in out else b"?"
res["event_at_prompt"] = until(b"[Event] Job " + jid + b" COMPLETED successfully.", 8)
pump(0.3)
tail = buf.replace(b"\r", b"")
i = tail.rfind(b"[Event]")
res["event_on_own_line"] = i > 0 and tail[i - 1:i] == b"\n"
res["prompt_redrawn"] = tail.endswith(b"client> ") and buf.count(b"client> ") > n_prompts
os.write(fd, b"\x04")                # Ctrl+D on an empty line
code = None
for _ in range(50):
    p, st = os.waitpid(pid, os.WNOHANG)
    if p:
        code = os.WEXITSTATUS(st) if os.WIFEXITED(st) else -1
        break
    pump(0.1)
res["ctrl_d_exit_0"] = code == 0
for k, v in res.items():
    print("%s=%s" % (k, v))
sys.stdout.flush()
open("/tmp/a4_pty_raw.txt", "wb").write(buf)
EOF
for k in prompt ctrl_c_fresh_prompt ctrl_c_alive nodes_after_ctrl_c half_line_discarded \
         event_at_prompt event_on_own_line prompt_redrawn ctrl_d_exit_0; do
    check "tty: $k" has /tmp/a4_pty.txt "$k=True"
done

# ---------------------------------------------------------------- collect the background checks
wait $FB;  rc_fb=$?
wait $NS;  rc_ns=$?
wait $TO;  rc_to=$?
check "fallback: no discovery reply line" has /tmp/a4_fallback.txt "[Client] No discovery reply, using fallback 127.0.0.1:$TCP."
check "fallback: connected and logged in" bash -c "grep -qF '[Client] Connected to Scheduler.' /tmp/a4_fallback.txt && grep -qF 'Logged in as fb.' /tmp/a4_fallback.txt && [ $rc_fb -eq 0 ]"
check "no scheduler, no fallback -> error, exit 1" bash -c "grep -qF '[Client] Error: no scheduler found via discovery and no fallback address given.' /tmp/a4_nosched.txt && [ $rc_ns -eq 1 ]"
check "silent scheduler -> request timeout after 10 s" has /tmp/a4_timeout.txt "[Client] No reply from scheduler (timeout)."
check "timeout -> client keeps going, exit 0" [ $rc_to -eq 0 ]

# ---------------------------------------------------------------- reconnect
{ printf 'nodes\n'; sleep 14; printf 'nodes\nexit\n'; } | $CLIENT -user lordz >/tmp/a4_reconnect.txt 2>&1 &
RC=$!
wait_for /tmp/a4_reconnect.txt "--- Cluster Status ---" 5
sleep 0.5
kill "$SCHED"; wait "$SCHED" 2>/dev/null
check "client noticed the scheduler went away" wait_for /tmp/a4_reconnect.txt "[Client] Connection lost. Reconnecting..." 5
sleep 2
start_scheduler /tmp/a4_sched2.log
check "client re-logged in automatically" wait_for /tmp/a4_reconnect.txt "[Client] Reconnected as lordz." 15
check "new scheduler saw lordz log in again" wait_for /tmp/a4_sched2.log "Client 'lordz' logged in" 2
wait $RC; rc=$?
check "commands work after reconnect" bash -c "[ \$(grep -cF -- '--- Cluster Status ---' /tmp/a4_reconnect.txt) -eq 2 ] && [ $rc -eq 0 ]"
check "no username prompt on reconnect" hasnt /tmp/a4_reconnect.txt "Username:"

echo
if [ $FAILS -eq 0 ]; then echo "A4 CLIENT: ALL PASS"; exit 0; fi
echo "A4 CLIENT: $FAILS FAILED (scheduler log: $LOG; outputs in /tmp/a4_*.txt)"
exit 1

#!/usr/bin/env python3
"""Fake client for testing the scheduler before the real ./client exists (Track A, A3).

    python3 tests/fakes/fake_client.py --port 8080 --user lordz --wait 3 \\
        nodes "submit hello -cores 1 -ram 64 -time 5 -prio 1" "status 1" "logs 1"

Logs in, runs each command (one argv string each) in order, prints every
S_REPLY text verbatim, prints S_LOG_DATA bytes followed by the S_LOG_END footer,
prints "[Event] <text>" whenever an event arrives, then keeps reading events
for --wait seconds before exiting.

Commands (same syntax as the real client):
  nodes | status <id> | logs <id> [-f] | cancel <id> | migrate <id> | crons |
  cancel-cron <id> | submit <binary> -cores N -ram MB -time S -prio 1-3
                     [-gpu N] [-preemptible] [-group G] [-every S] [-depends-on 1,2,g3]
Test-only extra:
  sleep <seconds>   keep printing events for that long, then continue

Paths containing '/' are made absolute (like realpath()), but a missing file is
NOT rejected here, so the scheduler's own check can be tested.
--stdin reads commands from stdin (one per line) after the argv commands.
Exit code: 0 ok, 1 connect/login failure, 2 connection lost. Stdlib only.
"""
import argparse
import os
import select
import shlex
import socket
import sys
import time
from collections import deque

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import osnwire as ow  # noqa: E402

REQUEST_TIMEOUT = 10.0
SUBMIT_USAGE = ("[Client] Usage: submit <binary> -cores N -ram MB -time S -prio 1-3 "
                "[-gpu N] [-preemptible] [-group G] [-every S] [-depends-on 1,2,g3]")


class Lost(Exception):
    pass


def out(text):
    sys.stdout.write(text)
    sys.stdout.flush()


class Client:
    def __init__(self, sock):
        self.sock = sock
        self.fb = ow.FrameBuffer()
        self.queue = deque()

    def send(self, t, d=None):
        ow.send(self.sock, t, d)

    def next_frame(self, deadline):
        """Next (type, msg) frame, printing events as they come; None at deadline."""
        while True:
            while self.queue:
                t, m = self.queue.popleft()
                if t == ow.MSG_S_EVENT:
                    out("[Event] %s\n" % m["text"])
                    continue
                return t, m
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            r, _, _ = select.select([self.sock], [], [], left)
            if not r:
                return None
            data = self.sock.recv(1 << 20)
            if not data:
                raise Lost()
            self.fb.feed(data)
            self.queue.extend(self.fb.frames())

    def wait_events(self, seconds):
        deadline = time.monotonic() + seconds
        while True:
            f = self.next_frame(deadline)
            if f is None:
                return
            out("[fake_client] unexpected %s\n" % ow.type_name(f[0]))

    def request(self, t, d=None):
        """Send one request and print its reply (and log data, for C_LOGS).
        `logs N -f` waits for the footer however long the job runs; Ctrl+C sends
        C_LOGS_STOP like the real client."""
        self.send(t, d)
        deadline = time.monotonic() + REQUEST_TIMEOUT
        while True:
            f = self.next_frame(deadline)
            if f is None:
                out("[Client] No reply from scheduler (timeout).\n")
                return
            ft, m = f
            if ft == ow.MSG_S_REPLY and m["req_type"] == t:
                text = m["text"].decode("utf-8", errors="replace")
                if text:
                    out(text if text.endswith("\n") else text + "\n")
                if t == ow.MSG_C_LOGS and m["status"] == 0:
                    if d.get("follow"):
                        try:
                            self.read_logs(time.monotonic() + 24 * 3600)
                        except KeyboardInterrupt:
                            self.send(ow.MSG_C_LOGS_STOP, {"job_id": d["job_id"]})
                            out("\n")
                            self.read_logs(time.monotonic() + 3)
                    else:
                        self.read_logs(deadline)
                return
            out("[fake_client] unexpected %s while waiting for a reply\n" % ow.type_name(ft))

    def read_logs(self, deadline):
        last = b"\n"
        while True:
            f = self.next_frame(deadline)
            if f is None:
                out("[Client] No reply from scheduler (timeout).\n")
                return
            ft, m = f
            if ft == ow.MSG_S_LOG_DATA:
                sys.stdout.flush()
                sys.stdout.buffer.write(m["data"])
                sys.stdout.buffer.flush()
                if m["data"]:
                    last = m["data"][-1:]
            elif ft == ow.MSG_S_LOG_END:
                if m["footer"]:
                    out("%s%s\n" % ("" if last == b"\n" else "\n", m["footer"]))
                return
            else:
                out("[fake_client] unexpected %s during logs\n" % ow.type_name(ft))


def parse_u32(s):
    if not s.isdigit():
        raise ValueError(s)
    v = int(s)
    if v > 0xFFFFFFFF:
        raise ValueError(s)
    return v


def parse_submit(words):
    """words after 'submit' -> C_SUBMIT dict, or None (usage printed)."""
    if not words:
        return None
    d = {"path": words[0], "gpus": 0, "preemptible": 0, "group": 0, "every_s": 0, "depends": ""}
    if "/" in d["path"]:
        d["path"] = os.path.realpath(d["path"])   # non-strict: missing files pass through
    nums = {"-cores": "cores", "-ram": "ram_mb", "-time": "time_s", "-prio": "prio",
            "-gpu": "gpus", "-group": "group", "-every": "every_s"}
    i = 1
    try:
        while i < len(words):
            w = words[i]
            if w == "-preemptible":
                d["preemptible"] = 1
                i += 1
            elif w in nums and i + 1 < len(words):
                d[nums[w]] = parse_u32(words[i + 1])
                i += 2
            elif w == "-depends-on" and i + 1 < len(words):
                d["depends"] = words[i + 1]
                i += 2
            else:
                return None
    except ValueError:
        return None
    if not all(k in d for k in ("cores", "ram_mb", "time_s", "prio")):
        return None
    return d


def run_command(c, line):
    words = shlex.split(line)
    if not words:
        return
    cmd, args = words[0], words[1:]
    one_id = {"status": ow.MSG_C_STATUS, "cancel": ow.MSG_C_CANCEL, "migrate": ow.MSG_C_MIGRATE}
    try:
        if cmd == "nodes":
            c.request(ow.MSG_C_NODES)
        elif cmd == "crons":
            c.request(ow.MSG_C_CRONS)
        elif cmd in one_id and len(args) == 1:
            c.request(one_id[cmd], {"job_id": parse_u32(args[0])})
        elif cmd == "cancel-cron" and len(args) == 1:
            c.request(ow.MSG_C_CANCEL_CRON, {"template_id": parse_u32(args[0])})
        elif cmd == "logs" and len(args) in (1, 2) and (len(args) == 1 or args[1] == "-f"):
            c.request(ow.MSG_C_LOGS, {"job_id": parse_u32(args[0]), "follow": 1 if len(args) == 2 else 0})
        elif cmd == "submit":
            d = parse_submit(args)
            if d is None:
                out(SUBMIT_USAGE + "\n")
            else:
                c.request(ow.MSG_C_SUBMIT, d)
        elif cmd == "sleep" and len(args) == 1:
            c.wait_events(float(args[0]))
        else:
            out("[Client] Unknown command '%s'.\n" % line)
    except ValueError:
        out("[Client] Bad number in '%s'.\n" % line)


def main():
    p = argparse.ArgumentParser(description="fake OSN client")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--user", required=True)
    p.add_argument("--wait", type=float, default=0.0, help="keep reading events this long at the end")
    p.add_argument("--stdin", action="store_true", help="also read commands from stdin")
    p.add_argument("commands", nargs="*")
    a = p.parse_args()

    try:
        sock = socket.create_connection((a.host, a.port), timeout=5)
        sock.settimeout(None)
    except OSError as e:
        out("[Client] Error: cannot connect to %s:%d: %s\n" % (a.host, a.port, e))
        return 1
    c = Client(sock)
    try:
        c.send(ow.MSG_C_HELLO, {"username": a.user})
        f = c.next_frame(time.monotonic() + REQUEST_TIMEOUT)
        if f is None or f[0] != ow.MSG_S_HELLO_ACK:
            out("[Client] Error: no login reply.\n")
            return 1
        out("%s\n" % f[1]["message"])
        if not f[1]["ok"]:
            return 1
        cmds = list(a.commands)
        if a.stdin:
            cmds += [line.rstrip("\n") for line in sys.stdin]
        for line in cmds:
            run_command(c, line)
        c.wait_events(a.wait)
    except Lost:
        out("[Client] Connection lost.\n")
        return 2
    except KeyboardInterrupt:
        pass
    finally:
        sock.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())

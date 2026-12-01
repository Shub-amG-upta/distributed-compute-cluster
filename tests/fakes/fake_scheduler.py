#!/usr/bin/env python3
"""Fake scheduler for testing the worker (Track C) before the merges.

It accepts one worker connection at a time, answers W_REGISTER with
S_REGISTER_ACK (ids 1001, 1002, ...), prints every message the worker sends on
one line, and sends commands typed on stdin (or read from --script FILE).

Every printed line starts with the seconds since start, e.g. "[  4.5] HB ...",
so tests can check timing.

Usage:
    python3 tests/fakes/fake_scheduler.py [--port 18500] [--script FILE] [--discovery-port P]

With --discovery-port it also answers UDP discovery like the real scheduler
(docs/00-base.md §7.5): "OSN_DISCOVER 1 worker|client" -> "OSN_SCHEDULER 1 <port>".

Commands (one per line; "#" starts a comment):
    start <job> <cmd> [time_s=10] [ram_mb=256] [attempt=1]   S_START_JOB, bare command
    startbin <job> <path> [time_s] [ram_mb] [attempt]        S_BIN_BEGIN/CHUNK.../END, then S_START_JOB
    startcached <job> <path> [time_s] [ram_mb] [attempt]     S_START_JOB with the file's hash, no transfer
    bin <path>                                               only the S_BIN_* transfer (no start)
    ckpt <job> <text>                                        S_CKPT_PUT (seq increments; "\n" appended)
    kill <job> cancel|preempt|migrate                        S_KILL_JOB
    drop                                                     close the worker connection
    raw <type> [hexpayload]                                  send any frame, e.g. "raw 0x9999" or
                                                             "raw 0x0206" (empty START_JOB = malformed)
    wait [seconds=10]                                        (script) wait until a worker is registered
    sleep <seconds>                                          (script) pause
    help
    quit
Optional arguments may also be given as key=value (time_s=5 ram_mb=64 cores=2 gpus=1 attempt=2).

Python 3 standard library only (+ osnwire.py next to this file).
"""
import argparse
import hashlib
import os
import queue
import select
import socket
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import osnwire as ow  # noqa: E402

T0 = time.monotonic()
_print_lock = threading.Lock()


def out(msg):
    """Print one line prefixed with the time since start (1 decimal)."""
    with _print_lock:
        sys.stdout.write("[%5.1f] %s\n" % (time.monotonic() - T0, msg))
        sys.stdout.flush()


KILL_REASONS = {"cancel": ow.KILL_CANCEL, "preempt": ow.KILL_PREEMPT, "migrate": ow.KILL_MIGRATE}
BYE_NAMES = {ow.BYE_DRAINED: "DRAINED", ow.BYE_SHUTDOWN: "SHUTDOWN"}


def end_name(n):
    return ow.END_NAMES[n] if 0 <= n < len(ow.END_NAMES) else str(n)


def describe(t, m):
    """One human-readable line for a message received from the worker."""
    if t == ow.MSG_W_HEARTBEAT:
        tel = ", ".join("(%d, %d, %d, %d)" % (e["job_id"], e["rss_kb"], e["minflt"] + e["majflt"], e["cpu_ms"])
                        for e in m["tel"])
        return "HB cpu=%d njobs=%d tel=[%s]" % (m["cpu_load"], m["njobs"], tel)
    if t == ow.MSG_W_CACHE_INV:
        return "INV n=%d [%s]" % (len(m["hash"]), " ".join(h[:8] for h in m["hash"]))
    if t == ow.MSG_W_JOB_STARTED:
        return "STARTED job %d pid %d" % (m["job_id"], m["pid"])
    if t == ow.MSG_W_JOB_OUTPUT:
        return "OUT job %d: %r" % (m["job_id"], m["data"])
    if t == ow.MSG_W_JOB_DONE:
        return ("DONE job %d result=%d reason=%s exit=%d sig=%d diag=%r peak=%d cpu=%d"
                % (m["job_id"], m["result"], end_name(m["end_reason"]), m["exit_code"],
                   m["term_signal"], m["diagnosis"], m["peak_rss_kb"], m["cpu_ms"]))
    if t == ow.MSG_W_CHECKPOINT:
        return "CKPT job %d %d bytes: %r" % (m["job_id"], len(m["data"]), m["data"])
    if t == ow.MSG_W_CACHE_MISS:
        return "MISS job %d hash %s..." % (m["job_id"], m["hash"][:8])
    if t == ow.MSG_W_DRAIN:
        return "DRAIN"
    if t == ow.MSG_W_BYE:
        return "BYE reason=%s" % BYE_NAMES.get(m["reason"], m["reason"])
    if t == ow.MSG_W_REGISTER:
        return "REGISTER (again?) %r" % m
    return "%s %r" % (ow.type_name(t), m)


class FakeScheduler:
    def __init__(self, port, discovery_port=None):
        self.port = port
        self.usock = None
        if discovery_port:
            self.usock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.usock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if hasattr(socket, "SO_REUSEPORT"):
                self.usock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            self.usock.bind(("0.0.0.0", discovery_port))
        self.next_id = 1001
        self.conn = None          # current worker socket
        self.fb = None            # its FrameBuffer
        self.wid = None           # id given to it, None until W_REGISTER
        self.ckpt_seq = 0
        self.registered = threading.Event()
        self.cmds = queue.Queue()
        self.wake_r, self.wake_w = os.pipe()
        self.lsock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.lsock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.lsock.bind(("0.0.0.0", port))
        self.lsock.listen(8)

    # ------------------------------------------------------------ connection
    def drop(self, why):
        if self.conn is None:
            return
        try:
            self.conn.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.conn.close()
        out("DISCONNECT worker %s (%s)" % (self.wid, why))
        self.conn, self.fb, self.wid = None, None, None
        self.registered.clear()

    def accept(self):
        s, addr = self.lsock.accept()
        if self.conn is not None:
            self.drop("replaced by a new connection")
        s.setblocking(True)
        self.conn, self.fb, self.wid = s, ow.FrameBuffer(), None
        out("CONNECT from %s:%d" % addr)

    def send(self, t, d):
        if self.conn is None:
            out("ERROR no worker connected; %s not sent" % ow.type_name(t))
            return False
        try:
            ow.send(self.conn, t, d)
        except OSError as e:
            self.drop("send failed: %s" % e)
            return False
        return True

    def on_readable(self):
        try:
            data = self.conn.recv(65536)
        except OSError as e:
            self.drop("recv error: %s" % e)
            return
        if not data:
            self.drop("worker closed the connection")
            return
        self.fb.feed(data)
        try:
            frames = self.fb.frames()
        except ValueError as e:
            self.drop("protocol error: %s" % e)
            return
        for t, m in frames:
            if t == ow.MSG_W_REGISTER and self.wid is None:
                self.wid = self.next_id
                self.next_id += 1
                out("REGISTER cores=%d ram=%d gpus=%d host=%s -> id %d"
                    % (m["cores"], m["ram_mb"], m["gpus"], m["hostname"], self.wid))
                self.send(ow.MSG_S_REGISTER_ACK, {"worker_id": self.wid})
                self.registered.set()
            elif self.wid is None:
                out("ERROR %s before W_REGISTER" % ow.type_name(t))
            else:
                out(describe(t, m))
            if self.conn is None:
                return

    # ------------------------------------------------------------ commands
    @staticmethod
    def parse_opts(args, names, defaults):
        """Positional optional args in the order of names, or key=value."""
        vals = dict(defaults)
        pos = 0
        for a in args:
            if "=" in a:
                k, v = a.split("=", 1)
                vals[k] = int(v)
            else:
                vals[names[pos]] = int(a)
                pos += 1
        return vals

    def start_job(self, job, cmd, hsh, opts):
        o = self.parse_opts(opts, ["time_s", "ram_mb", "attempt"],
                            {"time_s": 10, "ram_mb": 256, "attempt": 1, "cores": 1, "gpus": 0})
        msg = {"job_id": job, "attempt": o["attempt"], "cmd": cmd, "hash": hsh,
               "cores": o["cores"], "ram_mb": o["ram_mb"], "time_s": o["time_s"],
               "gpus": o["gpus"], "has_ckpt": 0}
        if self.send(ow.MSG_S_START_JOB, msg):
            out("-> START_JOB job=%d cmd=%s hash=%s time=%d ram=%d attempt=%d"
                % (job, cmd, hsh[:8] or '""', o["time_s"], o["ram_mb"], o["attempt"]))

    @staticmethod
    def file_hash(path):
        with open(path, "rb") as f:
            data = f.read()
        return data, hashlib.sha256(data).hexdigest()

    def send_binary(self, path):
        data, hsh = self.file_hash(path)
        name = os.path.basename(path)
        if not self.send(ow.MSG_S_BIN_BEGIN, {"hash": hsh, "name": name, "size": len(data)}):
            return None
        nchunks = 0
        for off in range(0, len(data), 65536):
            if not self.send(ow.MSG_S_BIN_CHUNK, {"hash": hsh, "data": data[off:off + 65536]}):
                return None
            nchunks += 1
        if not self.send(ow.MSG_S_BIN_END, {"hash": hsh}):
            return None
        out("-> BIN %s (%d bytes, %d chunks, sha256 %s...)" % (name, len(data), nchunks, hsh[:8]))
        return hsh

    def run(self, line):
        parts = line.split()
        if not parts:
            return
        c, a = parts[0], parts[1:]
        try:
            if c == "start" and len(a) >= 2:
                self.start_job(int(a[0]), a[1], "", a[2:])
            elif c == "startbin" and len(a) >= 2:
                hsh = self.send_binary(a[1])
                if hsh:
                    self.start_job(int(a[0]), os.path.basename(a[1]), hsh, a[2:])
            elif c == "startcached" and len(a) >= 2:
                _, hsh = self.file_hash(a[1])
                self.start_job(int(a[0]), os.path.basename(a[1]), hsh, a[2:])
            elif c == "bin" and len(a) == 1:
                self.send_binary(a[0])
            elif c == "ckpt" and len(a) >= 2:
                self.ckpt_seq += 1
                text = " ".join(a[1:]) + "\n"
                if self.send(ow.MSG_S_CKPT_PUT, {"job_id": int(a[0]), "seq": self.ckpt_seq,
                                                 "data": text.encode()}):
                    out("-> CKPT_PUT job=%s seq=%d %r" % (a[0], self.ckpt_seq, text))
            elif c == "kill" and len(a) == 2 and a[1] in KILL_REASONS:
                if self.send(ow.MSG_S_KILL_JOB, {"job_id": int(a[0]), "reason": KILL_REASONS[a[1]]}):
                    out("-> KILL_JOB job=%s reason=%s" % (a[0], a[1]))
            elif c == "raw" and len(a) in (1, 2):
                t = int(a[0], 0)
                payload = bytes.fromhex(a[1]) if len(a) == 2 else b""
                if self.conn is None:
                    out("ERROR no worker connected; raw frame not sent")
                else:
                    try:
                        self.conn.sendall(ow.frame(t, payload))
                        out("-> RAW type=0x%04x %d bytes" % (t, len(payload)))
                    except OSError as e:
                        self.drop("send failed: %s" % e)
            elif c == "drop":
                self.drop("dropped by command")
            elif c == "quit":
                out("quit")
                os._exit(0)
            else:
                out("commands: start startbin startcached bin ckpt kill raw drop wait sleep quit")
        except (ValueError, OSError) as e:
            out("ERROR %s: %s" % (line, e))

    def on_discovery(self):
        data, addr = self.usock.recvfrom(256)
        text = data.decode(errors="replace")
        if text in ("OSN_DISCOVER 1 worker", "OSN_DISCOVER 1 client"):
            self.usock.sendto(("OSN_SCHEDULER 1 %d" % self.port).encode(), addr)
            out("DISCOVER from %s:%d (%s) -> replied with TCP port %d" % (addr[0], addr[1], text.split()[-1], self.port))

    # ------------------------------------------------------------ loop
    def loop(self):
        out("listening on port %d" % self.port)
        if self.usock:
            out("answering discovery on UDP port %d" % self.usock.getsockname()[1])
        while True:
            rl = [self.lsock, self.wake_r] + ([self.conn] if self.conn else []) + ([self.usock] if self.usock else [])
            r, _, _ = select.select(rl, [], [])
            if self.usock and self.usock in r:
                self.on_discovery()
            if self.lsock in r:
                self.accept()
            if self.conn is not None and self.conn in r:
                self.on_readable()
            if self.wake_r in r:
                os.read(self.wake_r, 4096)
                while True:
                    try:
                        line = self.cmds.get_nowait()
                    except queue.Empty:
                        break
                    self.run(line)


def command_reader(fs, src):
    """Thread: feed command lines to the main loop; handles sleep and wait itself."""
    for raw in src:
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if parts[0] == "sleep" and len(parts) == 2:
            time.sleep(float(parts[1]))
            continue
        if parts[0] == "wait":
            secs = float(parts[1]) if len(parts) > 1 else 10.0
            if not fs.registered.wait(secs):
                out("ERROR wait: no worker registered within %.0f s" % secs)
            continue
        fs.cmds.put(line)
        os.write(fs.wake_w, b"x")
    # end of script / stdin EOF: keep serving until killed or "quit"


def main():
    ap = argparse.ArgumentParser(description="Fake OSN scheduler for worker tests")
    ap.add_argument("--port", type=int, default=18500)
    ap.add_argument("--script", help="file with one command per line (instead of stdin)")
    ap.add_argument("--discovery-port", type=int, help="also answer UDP discovery on this port")
    args = ap.parse_args()

    fs = FakeScheduler(args.port, args.discovery_port)
    src = open(args.script) if args.script else sys.stdin
    threading.Thread(target=command_reader, args=(fs, src), daemon=True).start()
    try:
        fs.loop()
    except KeyboardInterrupt:
        out("interrupted")


if __name__ == "__main__":
    main()

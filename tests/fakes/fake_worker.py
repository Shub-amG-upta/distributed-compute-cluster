#!/usr/bin/env python3
"""Fake worker for testing the scheduler without Track C (Track A, A2).

    python3 tests/fakes/fake_worker.py --port 8080 --cores 4 --ram 2048

Registers, heartbeats every 2 s, and "runs" every S_START_JOB it gets:
W_JOB_STARTED, then output spread over the run (every 0.5 s), then W_JOB_DONE
after --job-seconds. Also answers S_KILL_JOB, receives and verifies binaries
(S_BIN_*), and asks for missing binaries with W_CACHE_MISS.

Options:
  --host H --port P --cores N --ram MB --gpus N
  --no-heartbeat      never send W_HEARTBEAT (to provoke SUSPECTED/DEAD)
  --fail-jobs         every job ends FAILED with exit code 1
  --output-bytes N    each job prints N bytes of numbered lines (default: one hello line)
  --job-seconds S     how long each job "runs" (default 1)
  --slow-read         read the socket in small pieces with 50 ms pauses (backpressure tests)
  --read-chunk N      bytes per read with --slow-read (default 4096)
  --checkpoint        send a W_CHECKPOINT ("state <job>") right after each job starts

Every received frame is printed as "<- TYPE ..." so tests can check frame order.
Stdlib only.
"""
import argparse
import hashlib
import math
import os
import select
import socket
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import osnwire as ow  # noqa: E402

CHUNK_MAX = 65536          # max W_JOB_OUTPUT blob per frame
HEARTBEAT_S = 2.0
OUTPUT_TICK_S = 0.5


def log(*a):
    print(*a, flush=True)


def make_output(job_id, nbytes):
    if nbytes is None:
        return ("hello from fake job %d\n" % job_id).encode()
    out = bytearray()
    i = 1
    while len(out) < nbytes:
        out += b"fake job %d line %07d\n" % (job_id, i)
        i += 1
    return bytes(out[:nbytes])


class FakeWorker:
    def __init__(self, args):
        self.a = args
        self.sock = None
        self.wid = None
        self.fb = ow.FrameBuffer()
        self.jobs = {}            # job_id -> dict
        self.have = set()         # hashes received and verified
        self.bins = {}            # hash -> in-progress transfer
        self.next_hb = 0.0

    # ---------------------------------------------------------------- I/O
    def send(self, t, d=None):
        ow.send(self.sock, t, d)

    def send_output(self, job_id, data):
        for off in range(0, len(data), CHUNK_MAX):
            self.send(ow.MSG_W_JOB_OUTPUT, {"job_id": job_id, "data": data[off:off + CHUNK_MAX]})

    def connect(self):
        self.sock = socket.create_connection((self.a.host, self.a.port), timeout=5)
        self.sock.settimeout(None)
        self.send(ow.MSG_W_REGISTER, {"cores": self.a.cores, "ram_mb": self.a.ram,
                                      "gpus": self.a.gpus, "hostname": socket.gethostname()[:63]})
        t, m = ow.recv(self.sock)
        if t != ow.MSG_S_REGISTER_ACK:
            log("registration failed: got %s" % (ow.type_name(t) if t else "EOF"))
            sys.exit(1)
        self.wid = m["worker_id"]
        log("registered as worker %d" % self.wid)
        self.send(ow.MSG_W_CACHE_INV, {"hash": []})
        self.next_hb = time.monotonic() + HEARTBEAT_S

    # ---------------------------------------------------------------- jobs
    def heartbeat(self):
        now = time.monotonic()
        tel = []
        for jid, j in self.jobs.items():
            run = now - j["start"]
            tel.append({"job_id": jid, "rss_kb": 2048, "peak_rss_kb": 4096,
                        "minflt": 100 + int(run * 10), "majflt": 0, "cpu_ms": int(run * 1000)})
        self.send(ow.MSG_W_HEARTBEAT, {"cpu_load": 10, "njobs": len(self.jobs), "tel": tel})

    def start_job(self, m):
        jid = m["job_id"]
        h = m["hash"]
        if h and h not in self.have:
            log("cache miss for %s (job %d): asking the scheduler" % (h[:8], jid))
            self.send(ow.MSG_W_CACHE_MISS, {"job_id": jid, "hash": h})
            return
        now = time.monotonic()
        out = make_output(jid, self.a.output_bytes)
        # --output-bytes is spread over the run (every 0.5 s) so streaming can be
        # tested; the default one-line hello is sent in one piece right away.
        ticks = max(1, int(round(self.a.job_seconds / OUTPUT_TICK_S)))
        piece = len(out) if self.a.output_bytes is None else max(1, math.ceil(len(out) / ticks))
        self.jobs[jid] = {"start": now, "end": now + self.a.job_seconds, "out": out, "sent": 0,
                          "piece": piece, "next_out": now}
        self.send(ow.MSG_W_JOB_STARTED, {"job_id": jid, "pid": 40000 + jid})
        if self.a.checkpoint:
            self.send(ow.MSG_W_CHECKPOINT, {"job_id": jid, "data": b"state %d\n" % jid})
        log("job %d started (%s, attempt %d, %d bytes of output over %.1f s)"
            % (jid, m["cmd"], m["attempt"], len(out), self.a.job_seconds))

    def finish_job(self, jid, killed_reason=None):
        j = self.jobs.pop(jid)
        if killed_reason is None and j["sent"] < len(j["out"]):
            self.send_output(jid, j["out"][j["sent"]:])   # output always before DONE
        cpu = int((time.monotonic() - j["start"]) * 1000)
        d = {"job_id": jid, "exit_code": 0, "term_signal": 0, "peak_rss_kb": 4096,
             "cpu_ms": cpu, "diagnosis": ""}
        if killed_reason is not None:
            end = {ow.KILL_CANCEL: ow.END_CANCELLED, ow.KILL_PREEMPT: ow.END_PREEMPTED,
                   ow.KILL_MIGRATE: ow.END_MIGRATED}.get(killed_reason, ow.END_CANCELLED)
            d.update(result=ow.RESULT_KILLED, end_reason=end, term_signal=9,
                     diagnosis="Killed (%s)" % ow.END_NAMES[end].lower())
            log("job %d killed (%s)" % (jid, ow.END_NAMES[end]))
        elif self.a.fail_jobs:
            d.update(result=ow.RESULT_FAILED, end_reason=ow.END_EXITED, exit_code=1,
                     diagnosis="Exited with code 1")
            log("job %d FAILED (exit 1)" % jid)
        else:
            d.update(result=ow.RESULT_COMPLETED, end_reason=ow.END_EXITED)
            log("job %d COMPLETED" % jid)
        self.send(ow.MSG_W_JOB_DONE, d)

    def run_timers(self):
        now = time.monotonic()
        if not self.a.no_heartbeat and now >= self.next_hb:
            self.heartbeat()
            self.next_hb += HEARTBEAT_S
            if self.next_hb < now:
                self.next_hb = now + HEARTBEAT_S
        for jid in list(self.jobs):
            j = self.jobs[jid]
            if now >= j["next_out"] and j["sent"] < len(j["out"]):
                piece = j["out"][j["sent"]:j["sent"] + j["piece"]]
                self.send_output(jid, piece)
                j["sent"] += len(piece)
                j["next_out"] += OUTPUT_TICK_S
            if now >= j["end"]:
                self.finish_job(jid)

    def next_deadline(self):
        ds = [] if self.a.no_heartbeat else [self.next_hb]
        for j in self.jobs.values():
            ds.append(j["end"])
            if j["sent"] < len(j["out"]):
                ds.append(j["next_out"])
        if not ds:
            return 1.0
        return max(0.0, min(ds) - time.monotonic())

    # ------------------------------------------------------------ binaries
    def bin_begin(self, m):
        h = m["hash"]
        d = "/tmp/fake_worker_%d" % self.wid
        os.makedirs(d, exist_ok=True)
        name = os.path.basename(m["name"]) or "bin"
        path = os.path.join(d, "%s-%s" % (name, h))
        self.bins[h] = {"path": path, "f": open(path + ".part", "wb"), "sha": hashlib.sha256(),
                        "n": 0, "size": m["size"], "chunks": 0}
        log("<- S_BIN_BEGIN %s %s (%d bytes)" % (h[:8], name, m["size"]))

    def bin_chunk(self, m):
        b = self.bins.get(m["hash"])
        if b is None:
            log("<- S_BIN_CHUNK for unknown transfer %s" % m["hash"][:8])
            return
        b["f"].write(m["data"])
        b["sha"].update(m["data"])
        b["n"] += len(m["data"])
        b["chunks"] += 1

    def bin_end(self, m):
        h = m["hash"]
        b = self.bins.pop(h, None)
        if b is None:
            log("<- S_BIN_END for unknown transfer %s" % h[:8])
            return
        b["f"].close()
        log("<- S_BIN_END %s (after %d chunks)" % (h[:8], b["chunks"]))
        if b["sha"].hexdigest() == h and b["n"] == b["size"]:
            os.replace(b["path"] + ".part", b["path"])
            os.chmod(b["path"], 0o755)
            self.have.add(h)
            log("binary %s OK (%d bytes)" % (h[:8], b["n"]))
        else:
            os.unlink(b["path"] + ".part")
            log("binary MISMATCH %s (got %d bytes, sha256 %s)" % (h[:8], b["n"], b["sha"].hexdigest()[:8]))

    # ------------------------------------------------------------- frames
    def on_frame(self, t, m):
        if t == ow.MSG_S_START_JOB:
            log("<- S_START_JOB job=%d attempt=%d cmd=%s hash=%s cores=%d ram=%d time=%d gpus=%d has_ckpt=%d"
                % (m["job_id"], m["attempt"], m["cmd"], m["hash"][:8] or "-", m["cores"],
                   m["ram_mb"], m["time_s"], m["gpus"], m["has_ckpt"]))
            self.start_job(m)
        elif t == ow.MSG_S_KILL_JOB:
            log("<- S_KILL_JOB job=%d reason=%d" % (m["job_id"], m["reason"]))
            if m["job_id"] in self.jobs:
                self.finish_job(m["job_id"], killed_reason=m["reason"])
        elif t == ow.MSG_S_CKPT_PUT:
            log("<- S_CKPT_PUT job=%d seq=%d (%d bytes)" % (m["job_id"], m["seq"], len(m["data"])))
        elif t == ow.MSG_S_BIN_BEGIN:
            self.bin_begin(m)
        elif t == ow.MSG_S_BIN_CHUNK:
            self.bin_chunk(m)
        elif t == ow.MSG_S_BIN_END:
            self.bin_end(m)
        else:
            log("<- %s %r" % (ow.type_name(t), m))

    def loop(self):
        while True:
            r, _, _ = select.select([self.sock], [], [], self.next_deadline())
            if r:
                data = self.sock.recv(self.a.read_chunk if self.a.slow_read else 1 << 20)
                if not data:
                    log("scheduler closed the connection")
                    return
                self.fb.feed(data)
                for t, m in self.fb.frames():
                    self.on_frame(t, m)
                if self.a.slow_read:
                    time.sleep(0.05)
            self.run_timers()


def main():
    p = argparse.ArgumentParser(description="fake OSN worker")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--cores", type=int, default=4)
    p.add_argument("--ram", type=int, default=2048)
    p.add_argument("--gpus", type=int, default=0)
    p.add_argument("--no-heartbeat", action="store_true")
    p.add_argument("--fail-jobs", action="store_true")
    p.add_argument("--output-bytes", type=int, default=None)
    p.add_argument("--job-seconds", type=float, default=1.0)
    p.add_argument("--slow-read", action="store_true")
    p.add_argument("--read-chunk", type=int, default=4096)
    p.add_argument("--checkpoint", action="store_true")
    w = FakeWorker(p.parse_args())
    try:
        w.connect()
        w.loop()
    except KeyboardInterrupt:
        pass
    except (ConnectionError, OSError) as e:
        log("connection error: %s" % e)
        sys.exit(1)


if __name__ == "__main__":
    main()

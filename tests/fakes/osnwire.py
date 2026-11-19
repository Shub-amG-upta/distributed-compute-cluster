"""Python mirror of common/msg.c — the OSN wire protocol (docs/00-base.md §7).

Used by the fake worker / fake client / fake scheduler test tools. Stdlib only.

    import osnwire as ow
    ow.send(sock, ow.MSG_C_HELLO, {"username": "lordz"})
    t, msg = ow.recv(sock)          # -> (type, dict), or (None, None) on EOF

Field kinds: u8 u16 u32 u64 i32 i64, str (u16 len + utf-8 bytes),
blob (u32 len + bytes), and arrays (u16 count + elements).
"""
import struct

PROTO_VERSION = 1
FRAME_HDR = struct.Struct(">IHH")        # payload_len, type, version
FRAME_HDR_BYTES = FRAME_HDR.size         # 8
MAX_FRAME_BYTES = 4 * 1024 * 1024

# ---- message types (common/protocol.h) ----
MSG_W_REGISTER     = 0x0101
MSG_W_HEARTBEAT    = 0x0102
MSG_W_CACHE_INV    = 0x0103
MSG_W_JOB_STARTED  = 0x0104
MSG_W_JOB_OUTPUT   = 0x0105
MSG_W_JOB_DONE     = 0x0106
MSG_W_CHECKPOINT   = 0x0107
MSG_W_CACHE_MISS   = 0x0108
MSG_W_DRAIN        = 0x0109
MSG_W_BYE          = 0x010A
MSG_S_REGISTER_ACK = 0x0201
MSG_S_BIN_BEGIN    = 0x0202
MSG_S_BIN_CHUNK    = 0x0203
MSG_S_BIN_END      = 0x0204
MSG_S_CKPT_PUT     = 0x0205
MSG_S_START_JOB    = 0x0206
MSG_S_KILL_JOB     = 0x0207
MSG_C_HELLO        = 0x0301
MSG_C_NODES        = 0x0302
MSG_C_STATUS       = 0x0303
MSG_C_SUBMIT       = 0x0304
MSG_C_LOGS         = 0x0305
MSG_C_LOGS_STOP    = 0x0306
MSG_C_CANCEL       = 0x0307
MSG_C_MIGRATE      = 0x0308
MSG_C_CRONS        = 0x0309
MSG_C_CANCEL_CRON  = 0x030A
MSG_S_HELLO_ACK    = 0x0401
MSG_S_REPLY        = 0x0402
MSG_S_EVENT        = 0x0403
MSG_S_LOG_DATA     = 0x0404
MSG_S_LOG_END      = 0x0405

REPLY_OK, REPLY_ERR, REPLY_QUEUE_FULL = 0, 1, 2
BYE_DRAINED, BYE_SHUTDOWN = 0, 1
RESULT_COMPLETED, RESULT_FAILED, RESULT_KILLED = 1, 2, 3
KILL_CANCEL, KILL_PREEMPT, KILL_MIGRATE = 1, 2, 3
(END_NONE, END_EXITED, END_SIGNALED, END_TIMEOUT, END_MEMORY, END_CANCELLED,
 END_PREEMPTED, END_MIGRATED, END_EXEC_FAILED, END_SETUP_FAILED) = range(10)
END_NAMES = ["NONE", "EXITED", "SIGNALED", "TIMEOUT", "MEMORY", "CANCELLED",
             "PREEMPTED", "MIGRATED", "EXEC_FAILED", "SETUP_FAILED"]

_TEL = [("job_id", "u32"), ("rss_kb", "u64"), ("peak_rss_kb", "u64"),
        ("minflt", "u64"), ("majflt", "u64"), ("cpu_ms", "u64")]

# Normative field order: docs/00-base.md §7.4. ("name", ("array", element_kind_or_fields))
SCHEMA = {
    MSG_W_REGISTER:     [("cores", "u32"), ("ram_mb", "u32"), ("gpus", "u32"), ("hostname", "str")],
    MSG_W_HEARTBEAT:    [("cpu_load", "u32"), ("njobs", "u32"), ("tel", ("array", _TEL))],
    MSG_W_CACHE_INV:    [("hash", ("array", "str"))],
    MSG_W_JOB_STARTED:  [("job_id", "u32"), ("pid", "i32")],
    MSG_W_JOB_OUTPUT:   [("job_id", "u32"), ("data", "blob")],
    MSG_W_JOB_DONE:     [("job_id", "u32"), ("result", "u8"), ("end_reason", "u8"),
                         ("exit_code", "i32"), ("term_signal", "i32"),
                         ("peak_rss_kb", "u64"), ("cpu_ms", "u64"), ("diagnosis", "str")],
    MSG_W_CHECKPOINT:   [("job_id", "u32"), ("data", "blob")],
    MSG_W_CACHE_MISS:   [("job_id", "u32"), ("hash", "str")],
    MSG_W_DRAIN:        [],
    MSG_W_BYE:          [("reason", "u8")],
    MSG_S_REGISTER_ACK: [("worker_id", "u32")],
    MSG_S_BIN_BEGIN:    [("hash", "str"), ("name", "str"), ("size", "u64")],
    MSG_S_BIN_CHUNK:    [("hash", "str"), ("data", "blob")],
    MSG_S_BIN_END:      [("hash", "str")],
    MSG_S_CKPT_PUT:     [("job_id", "u32"), ("seq", "u32"), ("data", "blob")],
    MSG_S_START_JOB:    [("job_id", "u32"), ("attempt", "u32"), ("cmd", "str"), ("hash", "str"),
                         ("cores", "u32"), ("ram_mb", "u32"), ("time_s", "u32"), ("gpus", "u32"),
                         ("has_ckpt", "u8")],
    MSG_S_KILL_JOB:     [("job_id", "u32"), ("reason", "u8")],
    MSG_C_HELLO:        [("username", "str")],
    MSG_C_NODES:        [],
    MSG_C_STATUS:       [("job_id", "u32")],
    MSG_C_SUBMIT:       [("path", "str"), ("cores", "u32"), ("ram_mb", "u32"), ("time_s", "u32"),
                         ("prio", "u32"), ("gpus", "u32"), ("preemptible", "u8"),
                         ("group", "u32"), ("every_s", "u32"), ("depends", "str")],
    MSG_C_LOGS:         [("job_id", "u32"), ("follow", "u8")],
    MSG_C_LOGS_STOP:    [("job_id", "u32")],
    MSG_C_CANCEL:       [("job_id", "u32")],
    MSG_C_MIGRATE:      [("job_id", "u32")],
    MSG_C_CRONS:        [],
    MSG_C_CANCEL_CRON:  [("template_id", "u32")],
    MSG_S_HELLO_ACK:    [("ok", "u8"), ("message", "str")],
    MSG_S_REPLY:        [("req_type", "u16"), ("status", "u8"), ("value", "u32"), ("text", "blob")],
    MSG_S_EVENT:        [("text", "str")],
    MSG_S_LOG_DATA:     [("job_id", "u32"), ("data", "blob")],
    MSG_S_LOG_END:      [("job_id", "u32"), ("footer", "str")],
}

NAMES = {v: k[4:] for k, v in globals().items() if k.startswith("MSG_") and isinstance(v, int)}

_FMT = {"u8": ">B", "u16": ">H", "u32": ">I", "u64": ">Q", "i32": ">i", "i64": ">q"}


def type_name(t):
    return NAMES.get(t, "UNKNOWN")


# ---------------------------------------------------------------- encoding
def _enc_value(kind, v, out):
    if isinstance(kind, str) and kind in _FMT:
        out += struct.pack(_FMT[kind], v)
    elif kind == "str":
        b = v.encode("utf-8") if isinstance(v, str) else bytes(v)
        if len(b) > 0xFFFF:
            raise ValueError("str too long")
        out += struct.pack(">H", len(b)) + b
    elif kind == "blob":
        b = v.encode("utf-8") if isinstance(v, str) else bytes(v)
        out += struct.pack(">I", len(b)) + b
    elif isinstance(kind, tuple) and kind[0] == "array":
        elem = kind[1]
        out += struct.pack(">H", len(v))
        for item in v:
            if isinstance(elem, list):
                _enc_fields(elem, item, out)
            else:
                _enc_value(elem, item, out)
    else:
        raise ValueError("bad kind %r" % (kind,))


def _enc_fields(fields, d, out):
    for name, kind in fields:
        default = [] if isinstance(kind, tuple) else ("" if kind == "str" else b"" if kind == "blob" else 0)
        _enc_value(kind, d.get(name, default), out)


def encode(t, d=None):
    """dict -> payload bytes for message type t."""
    out = bytearray()
    _enc_fields(SCHEMA[t], d or {}, out)
    return bytes(out)


def frame(t, payload):
    if len(payload) > MAX_FRAME_BYTES:
        raise ValueError("frame too large")
    return FRAME_HDR.pack(len(payload), t, PROTO_VERSION) + payload


# ---------------------------------------------------------------- decoding
class _Reader:
    def __init__(self, b):
        self.b, self.off = b, 0

    def take(self, n):
        if self.off + n > len(self.b):
            raise ValueError("short payload")
        r = self.b[self.off:self.off + n]
        self.off += n
        return r


def _dec_value(kind, r):
    if isinstance(kind, str) and kind in _FMT:
        fmt = _FMT[kind]
        return struct.unpack(fmt, r.take(struct.calcsize(fmt)))[0]
    if kind == "str":
        (n,) = struct.unpack(">H", r.take(2))
        return r.take(n).decode("utf-8", errors="replace")
    if kind == "blob":
        (n,) = struct.unpack(">I", r.take(4))
        return bytes(r.take(n))
    if isinstance(kind, tuple) and kind[0] == "array":
        (n,) = struct.unpack(">H", r.take(2))
        elem = kind[1]
        return [_dec_fields(elem, r) if isinstance(elem, list) else _dec_value(elem, r)
                for _ in range(n)]
    raise ValueError("bad kind %r" % (kind,))


def _dec_fields(fields, r):
    return {name: _dec_value(kind, r) for name, kind in fields}


def decode(t, payload):
    """payload bytes -> dict. Raises ValueError on malformed input or leftover bytes."""
    if t not in SCHEMA:
        raise ValueError("unknown type 0x%04x" % t)
    r = _Reader(payload)
    d = _dec_fields(SCHEMA[t], r)
    if r.off != len(payload):
        raise ValueError("%d leftover bytes" % (len(payload) - r.off))
    return d


# ---------------------------------------------------------------- sockets
def send(sock, t, d=None):
    sock.sendall(frame(t, encode(t, d)))


def _recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return bytes(buf)


def recv(sock):
    """Blocking: read one frame -> (type, dict). (None, None) on clean EOF."""
    hdr = _recv_exact(sock, FRAME_HDR_BYTES)
    if hdr is None:
        return None, None
    plen, t, ver = FRAME_HDR.unpack(hdr)
    if ver != PROTO_VERSION or plen > MAX_FRAME_BYTES:
        raise ValueError("bad frame header")
    payload = _recv_exact(sock, plen) if plen else b""
    if payload is None:
        raise ValueError("EOF in the middle of a frame")
    return t, decode(t, payload)


class FrameBuffer:
    """For select()-based tools: feed bytes, pop complete (type, dict) frames."""

    def __init__(self):
        self.buf = bytearray()

    def feed(self, data):
        self.buf += data

    def frames(self):
        out = []
        while len(self.buf) >= FRAME_HDR_BYTES:
            plen, t, ver = FRAME_HDR.unpack(bytes(self.buf[:FRAME_HDR_BYTES]))
            if ver != PROTO_VERSION or plen > MAX_FRAME_BYTES:
                raise ValueError("bad frame header")
            if len(self.buf) < FRAME_HDR_BYTES + plen:
                break
            payload = bytes(self.buf[FRAME_HDR_BYTES:FRAME_HDR_BYTES + plen])
            del self.buf[:FRAME_HDR_BYTES + plen]
            out.append((t, decode(t, payload)))
        return out

"""Cross-check: every golden message written by the C test (tests/unit/test_msg)
must decode with osnwire.py and re-encode to IDENTICAL bytes.
Run from the repo root (make test does this):  python3 tests/fakes/test_osnwire.py
"""
import glob
import os
import socket
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import osnwire as ow  # noqa: E402


def main():
    files = sorted(glob.glob("tests/golden/*.bin"))
    if not files:
        print("no golden files found: run tests/unit/test_msg first (make test does)")
        return 1
    seen = set()
    failures = 0
    for path in files:
        raw = open(path, "rb").read()
        plen, t, ver = ow.FRAME_HDR.unpack(raw[:ow.FRAME_HDR_BYTES])
        payload = raw[ow.FRAME_HDR_BYTES:]
        name = os.path.basename(path)[:-4]
        try:
            assert ver == ow.PROTO_VERSION, "version"
            assert plen == len(payload), "length"
            assert ow.type_name(t) == name, "type name %s vs %s" % (ow.type_name(t), name)
            d = ow.decode(t, payload)
            again = ow.encode(t, d)
            assert again == payload, "re-encoded bytes differ"
            assert ow.frame(t, again) == raw, "frame differs"
            seen.add(t)
        except Exception as e:  # report every failure, not just the first
            failures += 1
            print("FAIL %s: %s" % (name, e))

    missing = [ow.type_name(t) for t in ow.SCHEMA if t not in seen]
    if missing:
        failures += 1
        print("FAIL: no golden file for: " + ", ".join(missing))

    # socket round-trip through send()/recv() and FrameBuffer
    a, b = socket.socketpair()
    ow.send(a, ow.MSG_S_EVENT, {"text": "Job 1 COMPLETED successfully."})
    ow.send(a, ow.MSG_W_HEARTBEAT, {"cpu_load": 5, "njobs": 1,
                                    "tel": [{"job_id": 1, "rss_kb": 10, "peak_rss_kb": 12,
                                             "minflt": 3, "majflt": 0, "cpu_ms": 7}]})
    t, d = ow.recv(b)
    if t != ow.MSG_S_EVENT or d["text"] != "Job 1 COMPLETED successfully.":
        failures += 1
        print("FAIL: socket round-trip (event)")
    fb = ow.FrameBuffer()
    fb.feed(b.recv(65536))
    frames = fb.frames()
    if len(frames) != 1 or frames[0][1]["tel"][0]["peak_rss_kb"] != 12:
        failures += 1
        print("FAIL: FrameBuffer round-trip (heartbeat)")
    a.close()
    b.close()

    if failures:
        print("%d failure(s)" % failures)
        return 1
    print("%d golden messages OK (C and Python codecs agree)" % len(files))
    return 0


if __name__ == "__main__":
    sys.exit(main())

# Track A (Wire, Client & Intake) — unit tests and tools.
# Pattern:  UNIT_TESTS += tests/unit/test_x
#           tests/unit/test_x: tests/unit/test_x.c <sources...> <headers...>
#           	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

WIRE_DEPS := common/wire.c common/util.c common/net.c common/wire.h common/util.h common/net.h \
             common/protocol.h common/types.h tests/unit/check.h

UNIT_TESTS += tests/unit/test_wire
tests/unit/test_wire: tests/unit/test_wire.c $(WIRE_DEPS)
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# test_msg must run before tests/fakes/test_osnwire.py: it (re)writes tests/golden/*.bin.
# The root 'test' target runs all unit tests first, then the Python check.
UNIT_TESTS += tests/unit/test_msg
tests/unit/test_msg: tests/unit/test_msg.c common/msg.c common/msg.h $(WIRE_DEPS)
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

UNIT_TESTS += tests/unit/test_log
tests/unit/test_log: tests/unit/test_log.c common/log.c common/util.c common/log.h common/util.h tests/unit/check.h
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# ---------------------------------------------------------------------------
# A1 — UDP scheduler discovery (spec §2C)
# common/discovery.c is part of common/*.c, so the scheduler, worker and client
# pick it up automatically. Prerequisite lists use $(wildcard ...) directly so
# they work regardless of where the root Makefile defines COMMON_SRC.
# ---------------------------------------------------------------------------
A1_COMMON_SRC := $(wildcard common/*.c)
A1_COMMON_HDR := $(wildcard common/*.h)
A1_TOOLS      := tools/discover_probe tools/discover_responder

UNIT_TESTS += tests/unit/test_discovery

# `make` also builds the debug tools
all: $(A1_TOOLS)

tests/unit/test_discovery: tests/unit/test_discovery.c tests/unit/check.h $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

tools/discover_probe: tools/discover_probe.c $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

tools/discover_responder: tools/discover_responder.c $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

.PHONY: clean-track-a-a1
clean: clean-track-a-a1
clean-track-a-a1:
	rm -f $(A1_TOOLS) tests/unit/test_discovery

# ---------------------------------------------------------------------------
# A2 — scheduler event loop and connections (spec §2A, §4A, §7)
# The ./scheduler binary itself is built by the root Makefile (it links
# tests/stubs/sched_stub.c until Track B's core.c is merged).
#   bash tests/e2e/a2_smoke.sh      end-to-end smoke test (needs python3)
# ---------------------------------------------------------------------------
UNIT_TESTS += tests/unit/test_logbuf

tests/unit/test_logbuf: tests/unit/test_logbuf.c tests/unit/check.h src/scheduler/logbuf.c \
                        src/scheduler/logbuf.h src/scheduler/sched_api.h $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

.PHONY: a2-smoke
a2-smoke: all
	bash tests/e2e/a2_smoke.sh

# ---------------------------------------------------------------------------
# A3 — client sessions and commands, scheduler side (spec §3, §4A queue-full)
# render.c and the new clients.c are linked into ./scheduler by the root Makefile.
#   bash tests/e2e/a3_sessions.sh   end-to-end test (fake worker + fake client)
# ---------------------------------------------------------------------------
.PHONY: a3-sessions
a3-sessions: all
	bash tests/e2e/a3_sessions.sh

# ---------------------------------------------------------------------------
# A4 — the interactive ./client program (spec §3)
# ./client is built by the root Makefile from src/client/*.c.
#   bash tests/e2e/a4_client.sh     end-to-end test (~30 s; uses a pseudo-terminal)
# ---------------------------------------------------------------------------
UNIT_TESTS += tests/unit/test_cmdparse

tests/unit/test_cmdparse: tests/unit/test_cmdparse.c tests/unit/check.h src/client/cmdparse.c \
                          src/client/cmdparse.h $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -Isrc/client -o $@ $(filter %.c,$^)

.PHONY: a4-client
a4-client: all
	bash tests/e2e/a4_client.sh

# ---------------------------------------------------------------------------
# A5 — streaming logs, `logs -f` (spec §6)
# Follow subscriptions live in src/scheduler/logbuf.c; test_logbuf covers them.
#   bash tests/e2e/a5_follow.sh     end-to-end test (~30 s)
# ---------------------------------------------------------------------------
.PHONY: a5-follow
a5-follow: all
	bash tests/e2e/a5_follow.sh

# ---------------------------------------------------------------------------
# A6 — binary and checkpoint transport (spec §13 transfer, §14 checkpoint transport)
# src/scheduler/transfer.c is linked into ./scheduler by the root Makefile.
#   bash tests/e2e/a6_transfer.sh   end-to-end test (fake workers + the real worker cache)
# ---------------------------------------------------------------------------
UNIT_TESTS += tests/unit/test_transfer

tests/unit/test_transfer: tests/unit/test_transfer.c tests/unit/check.h src/scheduler/transfer.c \
                          src/scheduler/transfer.h $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

.PHONY: a6-transfer
a6-transfer: all
	bash tests/e2e/a6_transfer.sh

# ---------------------------------------------------------------------------
# A7 — dependencies, groups and cron (spec §8, §12)
# deps.c and cron.c are linked into ./scheduler by the root Makefile. Their unit
# tests run against the stub brain (tests/stubs/sched_stub.c).
#   bash tests/e2e/a7_deps_cron.sh  end-to-end test
# ---------------------------------------------------------------------------
UNIT_TESTS += tests/unit/test_deps tests/unit/test_cron

tests/unit/test_deps: tests/unit/test_deps.c tests/unit/check.h src/scheduler/deps.c src/scheduler/deps.h \
                      tests/stubs/sched_stub.c src/scheduler/sched_api.h $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

tests/unit/test_cron: tests/unit/test_cron.c tests/unit/check.h src/scheduler/cron.c src/scheduler/cron.h \
                      src/scheduler/deps.c tests/stubs/sched_stub.c src/scheduler/sched_api.h \
                      $(A1_COMMON_SRC) $(A1_COMMON_HDR)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

.PHONY: a7-deps-cron
a7-deps-cron: all
	bash tests/e2e/a7_deps_cron.sh

# OSN Distributed Compute Cluster — root Makefile (Day 0).
# Tracks never edit this file: they add targets in mk/track-a.mk, mk/track-b.mk, mk/track-c.mk.
# Works with GNU make 3.81 (macOS) and 4.x (Linux).

CC      ?= cc
CFLAGS  ?= -std=gnu11 -g -O1 -Wall -Wextra -Werror -Wno-unused-parameter
CFLAGS  += -Icommon -Isrc/scheduler
LDLIBS  ?=

COMMON_SRC := $(wildcard common/*.c)
COMMON_HDR := $(wildcard common/*.h)

# ---------------------------------------------------------------------------
# The three programs. Sources live in src/<prog>/; binaries go to the repo root
# (./scheduler, ./worker, ./client) exactly as the spec's command lines expect.
# A program is only built once its src/<prog>/main.c exists, so each track
# branch compiles on its own before the merges.
# ---------------------------------------------------------------------------
SCHED_SRC  := $(wildcard src/scheduler/*.c)
SCHED_HDR  := $(wildcard src/scheduler/*.h)
ifeq ($(wildcard src/scheduler/core.c),)
  # Track B's brain is not on this branch yet (track-a before Merge M1): link the stub.
  SCHED_SRC += $(wildcard tests/stubs/sched_stub.c)
endif
WORKER_SRC := $(wildcard src/worker/*.c)
WORKER_HDR := $(wildcard src/worker/*.h)
CLIENT_SRC := $(wildcard src/client/*.c)
CLIENT_HDR := $(wildcard src/client/*.h)

BINS :=
ifneq ($(wildcard src/scheduler/main.c),)
  BINS += scheduler
endif
ifneq ($(wildcard src/worker/main.c),)
  BINS += worker
endif
ifneq ($(wildcard src/client/main.c),)
  BINS += client
endif

UNIT_TESTS :=
TOOLS      :=

# 'all' must be the first rule so it is the default goal (before the includes).
all: $(BINS) $(TOOLS)
	@echo "built: $(if $(strip $(BINS)),$(BINS),no programs yet)"

scheduler: $(COMMON_SRC) $(SCHED_SRC) $(COMMON_HDR) $(SCHED_HDR)
	$(CC) $(CFLAGS) -o $@ $(COMMON_SRC) $(SCHED_SRC) $(LDLIBS)

worker: $(COMMON_SRC) $(WORKER_SRC) $(COMMON_HDR) $(WORKER_HDR)
	$(CC) $(CFLAGS) -Isrc/worker -o $@ $(COMMON_SRC) $(WORKER_SRC) $(LDLIBS)

client: $(COMMON_SRC) $(CLIENT_SRC) $(COMMON_HDR) $(CLIENT_HDR)
	$(CC) $(CFLAGS) -Isrc/client -o $@ $(COMMON_SRC) $(CLIENT_SRC) $(LDLIBS)

# ---------------------------------------------------------------------------
# Per-track targets (unit tests, tools). Each file does: UNIT_TESTS += ...
# ---------------------------------------------------------------------------
-include $(wildcard mk/*.mk)

# ---------------------------------------------------------------------------
# Test job programs: tests/progs/*.c -> tests/bin/<name>
# Built with warnings but without -Werror/optimisation: some of them crash on purpose.
# ---------------------------------------------------------------------------
PROG_CFLAGS := -std=gnu11 -g -O0 -Wall -Wextra -Wno-unused-parameter
PROG_SRC    := $(filter-out tests/progs/pad.c,$(wildcard tests/progs/*.c))
PROG_BINS   := $(patsubst tests/progs/%.c,tests/bin/%,$(PROG_SRC))
ifneq ($(wildcard tests/progs/hello.c),)
  PROG_BINS += tests/bin/hello2
endif
ifneq ($(wildcard tests/progs/pad.c),)
  PROG_BINS += tests/bin/pad_a tests/bin/pad_b tests/bin/pad_c
endif

progs: $(PROG_BINS)
	@echo "test programs: $(if $(strip $(PROG_BINS)),$(notdir $(PROG_BINS)),none yet)"

tests/bin/%: tests/progs/%.c
	@mkdir -p tests/bin
	$(CC) $(PROG_CFLAGS) -o $@ $<

tests/bin/hello2: tests/progs/hello.c
	@mkdir -p tests/bin
	$(CC) $(PROG_CFLAGS) -DVARIANT=2 -o $@ $<

tests/bin/pad_%: tests/progs/pad.c
	@mkdir -p tests/bin
	$(CC) $(PROG_CFLAGS) -DPAD_ID=$* -o $@ $<

# Copy test programs somewhere the 'nobody' user can execute them
# (home directories are often not traversable by nobody; sudo also resets PATH).
testbin: progs
	@mkdir -p /tmp/osn_testbin
	@if [ -n "$(PROG_BINS)" ]; then cp $(PROG_BINS) /tmp/osn_testbin/; fi
	@chmod 755 /tmp/osn_testbin
	@chmod 755 /tmp/osn_testbin/* 2>/dev/null || true
	@echo "test programs copied to /tmp/osn_testbin"

# ---------------------------------------------------------------------------
# make test: build and run every registered unit test, then the Python check.
# ---------------------------------------------------------------------------
test: $(UNIT_TESTS)
	@set -e; for t in $(UNIT_TESTS); do echo "== $$t"; ./$$t; done
	@if [ -f tests/fakes/test_osnwire.py ]; then echo "== tests/fakes/test_osnwire.py"; python3 tests/fakes/test_osnwire.py; fi
	@echo "ALL TESTS PASSED"

clean:
	rm -f scheduler worker client $(UNIT_TESTS) $(TOOLS)
	rm -rf tests/bin *.dSYM tests/unit/*.dSYM tools/*.dSYM

.PHONY: all progs testbin test clean

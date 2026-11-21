# Track C (Worker Runtime) — unit tests and tools.
# Pattern:  UNIT_TESTS += tests/unit/test_x
#           tests/unit/test_x: tests/unit/test_x.c <sources...> <headers...>
#           	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)
#
# The worker binary itself is built by the root Makefile (it links every
# src/worker/*.c once src/worker/main.c exists).

UNIT_TESTS += tests/unit/test_sha256
tests/unit/test_sha256: tests/unit/test_sha256.c common/sha256.c common/sha256.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# C1: worker job table
UNIT_TESTS += tests/unit/test_wjobs
tests/unit/test_wjobs: tests/unit/test_wjobs.c src/worker/wjobs.c src/worker/wjobs.h \
                       common/protocol.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Isrc/worker -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# End-to-end tests (need the worker + python3, take a few seconds; not part of `make test`).
#   make e2e-c1      registration, clamping, heartbeats, reconnect (tests/e2e/c1_register.sh)
e2e-c1: worker
	bash tests/e2e/c1_register.sh

.PHONY: e2e-c1

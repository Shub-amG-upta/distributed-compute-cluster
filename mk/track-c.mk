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

# C2: sandboxed launch. It runs programs from tests/bin, so they are built first
# (order-only prerequisites after the '|': built if missing, but not a reason to relink).
UNIT_TESTS += tests/unit/test_sandbox
tests/unit/test_sandbox: tests/unit/test_sandbox.c src/worker/sandbox.c common/net.c \
                         src/worker/sandbox.h common/net.h common/types.h tests/unit/check.h \
                       | tests/bin/print_limits tests/bin/hello tests/bin/stderr_only tests/bin/sleeper \
                         tests/bin/write_probe tests/bin/fork_many
	$(CC) $(CFLAGS) -Isrc/worker -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# C2 + C6: cache lookup, receive/verify, LRU eviction, inventory (uses tests/bin/pad_*)
UNIT_TESTS += tests/unit/test_cache
tests/unit/test_cache: tests/unit/test_cache.c src/worker/cache.c src/worker/sandbox.c src/worker/wjobs.c \
                       common/net.c common/util.c common/sha256.c common/log.c \
                       src/worker/cache.h src/worker/sandbox.h src/worker/wjobs.h common/types.h tests/unit/check.h \
                     | tests/bin/pad_a tests/bin/pad_b tests/bin/pad_c tests/bin/hello
	$(CC) $(CFLAGS) -Isrc/worker -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# C3: crash diagnosis
UNIT_TESTS += tests/unit/test_diag
tests/unit/test_diag: tests/unit/test_diag.c src/worker/diag.c src/worker/sandbox.c common/net.c \
                      src/worker/diag.h src/worker/sandbox.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Isrc/worker -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# C4: live telemetry
UNIT_TESTS += tests/unit/test_telemetry
tests/unit/test_telemetry: tests/unit/test_telemetry.c src/worker/telemetry.c \
                           src/worker/telemetry.h src/worker/wjobs.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Isrc/worker -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# C7: checkpoints (pending table, expiry, change detection)
UNIT_TESTS += tests/unit/test_ckpt
tests/unit/test_ckpt: tests/unit/test_ckpt.c src/worker/ckpt.c src/worker/wjobs.c src/worker/sandbox.c \
                      common/net.c common/util.c common/log.c \
                      src/worker/ckpt.h src/worker/wjobs.h src/worker/sandbox.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Isrc/worker -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

# End-to-end tests (need the worker + python3, take a few seconds; not part of `make test`).
#   make e2e-c1      registration, clamping, heartbeats, reconnect (tests/e2e/c1_register.sh)
#   make e2e-c2      sandboxed launch through the fake scheduler   (tests/e2e/c2_launch.sh)
#   make e2e-c3      output, deadlines, reaping, diagnoses          (tests/e2e/c3_jobs.sh)
#   make e2e-c4      telemetry in heartbeats, cancel/preempt/migrate (tests/e2e/c4_telemetry_kill.sh)
#   make e2e-c5      drain, SIGTERM, discovery + fallback, rediscovery (tests/e2e/c5_drain.sh)
#   make e2e-c6      executable cache: transfer, hit, miss, LRU, inventory (tests/e2e/c6_cache.sh)
#   make e2e-c7      checkpoints: periodic, migrate, placed before start (tests/e2e/c7_ckpt.sh)
e2e-c1: worker
	bash tests/e2e/c1_register.sh

e2e-c2: worker progs
	bash tests/e2e/c2_launch.sh

e2e-c3: worker progs
	bash tests/e2e/c3_jobs.sh

e2e-c4: worker progs
	bash tests/e2e/c4_telemetry_kill.sh

e2e-c5: worker progs
	bash tests/e2e/c5_drain.sh

e2e-c6: worker progs
	bash tests/e2e/c6_cache.sh

e2e-c7: worker progs
	bash tests/e2e/c7_ckpt.sh

.PHONY: e2e-c1 e2e-c2 e2e-c3 e2e-c4 e2e-c5 e2e-c6 e2e-c7

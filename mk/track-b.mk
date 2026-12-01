# Track B (Scheduler Brain) — unit tests and tools.
# Pattern:  UNIT_TESTS += tests/unit/test_x
#           tests/unit/test_x: tests/unit/test_x.c <sources...> <headers...>
#           	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

UNIT_TESTS += tests/unit/test_names
tests/unit/test_names: tests/unit/test_names.c common/names.c common/names.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

TRACKB_SRC := src/scheduler/core.c src/scheduler/pass.c src/scheduler/choose.c \
              src/scheduler/fault.c src/scheduler/control.c src/scheduler/quota.c \
              src/scheduler/preempt.c

UNIT_TESTS += tests/unit/test_core
tests/unit/test_core: tests/unit/test_core.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

UNIT_TESTS += tests/unit/test_pass
tests/unit/test_pass: tests/unit/test_pass.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

UNIT_TESTS += tests/unit/test_choose
tests/unit/test_choose: tests/unit/test_choose.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

UNIT_TESTS += tests/unit/test_fault
tests/unit/test_fault: tests/unit/test_fault.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

UNIT_TESTS += tests/unit/test_control
tests/unit/test_control: tests/unit/test_control.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

UNIT_TESTS += tests/unit/test_quota
tests/unit/test_quota: tests/unit/test_quota.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

UNIT_TESTS += tests/unit/test_preempt
tests/unit/test_preempt: tests/unit/test_preempt.c $(TRACKB_SRC) tests/stubs/out_stub.c $(COMMON_SRC)
	$(CC) $(CFLAGS) -o $@ $^

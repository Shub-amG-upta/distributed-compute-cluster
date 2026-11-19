# Track B (Scheduler Brain) — unit tests and tools.
# Pattern:  UNIT_TESTS += tests/unit/test_x
#           tests/unit/test_x: tests/unit/test_x.c <sources...> <headers...>
#           	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

UNIT_TESTS += tests/unit/test_names
tests/unit/test_names: tests/unit/test_names.c common/names.c common/names.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

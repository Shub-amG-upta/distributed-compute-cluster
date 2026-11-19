# Track C (Worker Runtime) — unit tests and tools.
# Pattern:  UNIT_TESTS += tests/unit/test_x
#           tests/unit/test_x: tests/unit/test_x.c <sources...> <headers...>
#           	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

UNIT_TESTS += tests/unit/test_sha256
tests/unit/test_sha256: tests/unit/test_sha256.c common/sha256.c common/sha256.h common/types.h tests/unit/check.h
	$(CC) $(CFLAGS) -Itests/unit -o $@ $(filter %.c,$^) $(LDLIBS)

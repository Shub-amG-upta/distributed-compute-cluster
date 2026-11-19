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

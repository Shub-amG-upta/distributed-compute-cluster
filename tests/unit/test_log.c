/* Checks log_line formatting by redirecting stdout into a pipe. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "log.h"
#include "util.h"

static void capture(char *out, size_t n, void (*fn)(void))
{
    int p[2];
    if (pipe(p) != 0) { CHECK(0); return; }
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    dup2(p[1], STDOUT_FILENO);
    fn();
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    close(p[1]);
    ssize_t r = read(p[0], out, n - 1);
    out[r > 0 ? r : 0] = '\0';
    close(p[0]);
}

static void sched_line(void)  { log_set_component("SCHEDULER"); log_line("Job %u SUBMITTED by %s", 7u, "lordz"); }
static void worker_unreg(void) { log_set_component("WORKER"); log_set_worker_id(-1); log_line("Looking for scheduler"); }
static void worker_reg(void)  { log_set_component("WORKER"); log_set_worker_id(1001); log_line("Heartbeat active."); }
static void error_tag(void)   { log_tag("ERROR", "Job %u Failed. Diagnosis: %s.", 10u, "Exited with code 127 (command not found)"); }

int main(void)
{
    char buf[512];

    capture(buf, sizeof buf, sched_line);
    /* "[HH:MM:SS] [SCHEDULER] Job 7 SUBMITTED by lordz\n" */
    CHECK(buf[0] == '[' && buf[3] == ':' && buf[6] == ':' && buf[9] == ']');
    CHECK_EQ_STR(buf + 11, "[SCHEDULER] Job 7 SUBMITTED by lordz\n");

    capture(buf, sizeof buf, worker_unreg);
    CHECK_EQ_STR(buf + 11, "[WORKER] Looking for scheduler\n");

    capture(buf, sizeof buf, worker_reg);
    CHECK_EQ_STR(buf + 11, "[WORKER 1001] Heartbeat active.\n");

    capture(buf, sizeof buf, error_tag);
    CHECK_EQ_STR(buf + 11, "[ERROR] Job 10 Failed. Diagnosis: Exited with code 127 (command not found).\n");

    /* util */
    uint32_t v = 0;
    CHECK_EQ_INT(parse_u32("8080", &v), 0);
    CHECK_EQ_INT(v, 8080);
    CHECK_EQ_INT(parse_u32("4294967295", &v), 0);
    CHECK_EQ_INT(parse_u32("4294967296", &v), -1);
    CHECK_EQ_INT(parse_u32("", &v), -1);
    CHECK_EQ_INT(parse_u32("12a", &v), -1);
    CHECK_EQ_INT(parse_u32("-1", &v), -1);
    char small[4];
    CHECK_EQ_INT((int)strlcpy_osn(small, "abcdef", sizeof small), 6);
    CHECK_EQ_STR(small, "abc");
    int64_t a = now_ms();
    usleep(20000);
    CHECK(now_ms() - a >= 15);

    return CHECK_SUMMARY();
}

/* Unit test for the client's command parser (src/client/cmdparse.c, A4). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "cmdparse.h"

static cmd_t c;
static char err[2048];

static int P(const char *line) { return parse_command(line, &c, err, sizeof err); }

static int is_submit_usage(void) { return strcmp(err, SUBMIT_USAGE) == 0; }

int main(void)
{
    /* empty lines and whitespace */
    CHECK_EQ_INT(P(""), 0);            CHECK_EQ_INT(c.kind, CMD_NONE);
    CHECK_EQ_INT(P("   \t  \n"), 0);   CHECK_EQ_INT(c.kind, CMD_NONE);
    CHECK_EQ_INT(P("  nodes  \r\n"), 0); CHECK_EQ_INT(c.kind, CMD_NODES);
    CHECK_EQ_INT(cmd_msg_type(&c), MSG_C_NODES);
    CHECK_EQ_INT(P("nodes extra"), -1);

    /* local commands */
    CHECK_EQ_INT(P("exit"), 0);  CHECK_EQ_INT(c.kind, CMD_EXIT);  CHECK_EQ_INT(cmd_msg_type(&c), 0);
    CHECK_EQ_INT(P("quit"), 0);  CHECK_EQ_INT(c.kind, CMD_EXIT);
    CHECK_EQ_INT(P("help"), 0);  CHECK_EQ_INT(c.kind, CMD_HELP);
    CHECK(strstr(cmd_help_text(), "logs <job_id> [-f]") != NULL);

    /* one-id commands */
    CHECK_EQ_INT(P("status 12"), 0); CHECK_EQ_INT(c.kind, CMD_STATUS); CHECK_EQ_INT(c.id, 12);
    CHECK_EQ_INT(P("status"), -1);   CHECK_EQ_STR(err, "[Client] Usage: status <job_id>");
    CHECK_EQ_INT(P("status abc"), -1);
    CHECK_EQ_INT(P("status -1"), -1);
    CHECK_EQ_INT(P("status 1 2"), -1);
    CHECK_EQ_INT(P("cancel 3"), 0);  CHECK_EQ_INT(c.kind, CMD_CANCEL);  CHECK_EQ_INT(cmd_msg_type(&c), MSG_C_CANCEL);
    CHECK_EQ_INT(P("migrate 4"), 0); CHECK_EQ_INT(c.kind, CMD_MIGRATE); CHECK_EQ_INT(c.id, 4);
    CHECK_EQ_INT(P("cancel-cron 2"), 0); CHECK_EQ_INT(c.kind, CMD_CANCEL_CRON);
    CHECK_EQ_INT(P("crons"), 0);     CHECK_EQ_INT(c.kind, CMD_CRONS);

    /* logs with and without -f */
    CHECK_EQ_INT(P("logs 5"), 0);    CHECK_EQ_INT(c.kind, CMD_LOGS); CHECK_EQ_INT(c.id, 5); CHECK_EQ_INT(c.follow, 0);
    CHECK_EQ_INT(P("logs 5 -f"), 0); CHECK_EQ_INT(c.follow, 1);
    CHECK_EQ_INT(P("logs -f 5"), -1);
    CHECK_EQ_INT(P("logs 5 -x"), -1); CHECK_EQ_STR(err, "[Client] Usage: logs <job_id> [-f]");
    CHECK_EQ_INT(P("logs"), -1);

    /* unknown command */
    CHECK_EQ_INT(P("frobnicate 1"), -1);
    CHECK_EQ_STR(err, "[Client] Unknown command 'frobnicate'. Type 'help'.");

    /* submit: valid, bare command */
    CHECK_EQ_INT(P("submit hello -cores 2 -ram 64 -time 5 -prio 1"), 0);
    CHECK_EQ_INT(c.kind, CMD_SUBMIT);
    CHECK_EQ_STR(c.submit.path, "hello");
    CHECK_EQ_INT(c.submit.cores, 2); CHECK_EQ_INT(c.submit.ram_mb, 64);
    CHECK_EQ_INT(c.submit.time_s, 5); CHECK_EQ_INT(c.submit.prio, 1);
    CHECK_EQ_INT(c.submit.gpus, 0); CHECK_EQ_INT(c.submit.preemptible, 0);
    CHECK_EQ_STR(c.submit.depends, "");

    /* flags in odd order, -preemptible without value, -depends-on raw */
    CHECK_EQ_INT(P("submit job -prio 3 -preemptible -time 9 -depends-on 1,g3 -ram 10 -gpu 1 -cores 1 -group 7"), 0);
    CHECK_EQ_INT(c.submit.prio, 3); CHECK_EQ_INT(c.submit.time_s, 9); CHECK_EQ_INT(c.submit.ram_mb, 10);
    CHECK_EQ_INT(c.submit.cores, 1); CHECK_EQ_INT(c.submit.gpus, 1); CHECK_EQ_INT(c.submit.group, 7);
    CHECK_EQ_INT(c.submit.preemptible, 1);
    CHECK_EQ_STR(c.submit.depends, "1,g3");
    CHECK_EQ_INT(P("submit job -cores 1 -ram 1 -time 1 -prio 2 -preemptible"), 0);   /* -preemptible last */
    CHECK_EQ_INT(c.submit.preemptible, 1);
    CHECK_EQ_INT(P("submit job -cores 1 -ram 1 -time 1 -prio 2 -every 30"), 0);
    CHECK_EQ_INT(c.submit.every_s, 30);

    /* submit: invalid variants -> the usage line */
    CHECK_EQ_INT(P("submit hello -cores 1 -ram 64 -time 5"), -1);           CHECK(is_submit_usage()); /* no -prio */
    CHECK_EQ_INT(P("submit hello -cores 1 -ram 64 -time 5 -prio 0"), -1);   CHECK(is_submit_usage());
    CHECK_EQ_INT(P("submit hello -cores 1 -ram 64 -time 5 -prio 4"), -1);   CHECK(is_submit_usage());
    CHECK_EQ_INT(P("submit hello -cores x -ram 64 -time 5 -prio 1"), -1);   CHECK(is_submit_usage());
    CHECK_EQ_INT(P("submit hello -cores 1 -ram 64 -time 5 -prio"), -1);     CHECK(is_submit_usage()); /* missing value */
    CHECK_EQ_INT(P("submit hello -cores 1 -ram 64 -time 5 -prio 1 -bogus 3"), -1); CHECK(is_submit_usage());
    CHECK_EQ_INT(P("submit -cores 1 -ram 64 -time 5 -prio 1"), -1);         CHECK(is_submit_usage()); /* no binary */
    CHECK_EQ_INT(P("submit"), -1);                                          CHECK(is_submit_usage());

    /* submit: a path with '/' is resolved to an absolute path */
    char tmpl[] = "/tmp/osn_cmdparse_XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(fd >= 0);
    close(fd);
    char line[512], expect[512];
    const char *base = strrchr(tmpl, '/') + 1;
    snprintf(line, sizeof line, "submit /tmp/../tmp/./%s -cores 1 -ram 1 -time 1 -prio 1", base);
    char *real = realpath(tmpl, NULL);           /* /tmp may itself be a symlink (macOS) */
    snprintf(expect, sizeof expect, "%s", real ? real : tmpl);
    free(real);
    CHECK_EQ_INT(P(line), 0);
    CHECK_EQ_STR(c.submit.path, expect);
    unlink(tmpl);

    CHECK_EQ_INT(P("submit ./no/such/osn_binary -cores 1 -ram 1 -time 1 -prio 1"), -1);
    CHECK_EQ_STR(err, "[Client] Error: ./no/such/osn_binary: No such file or directory");

    return CHECK_SUMMARY();
}

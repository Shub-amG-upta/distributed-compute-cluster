/*
 * cmdparse.c — turn one typed line into a cmd_t (Track A, A4).
 *
 *   nodes | status <id> | submit <binary> <flags> | logs <id> [-f] |
 *   cancel <id> | migrate <id> | crons | cancel-cron <id> | help | exit | quit
 *
 * The scheduler re-validates everything (it is the authority); checks here
 * only catch typos early with a usage line.
 */
#include "cmdparse.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

#define MAX_WORDS 32
#define LINE_MAX_LEN 4096

/* Split on spaces/tabs (and a trailing \r\n). Words point into buf. */
static int split_words(const char *line, char *buf, size_t bufsz, char *words[MAX_WORDS])
{
    strlcpy_osn(buf, line, bufsz);
    int n = 0;
    char *p = buf;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            *p++ = '\0';
        if (*p == '\0')
            break;
        if (n == MAX_WORDS)
            return -1;
        words[n++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
            p++;
    }
    return n;
}

static int parse_id(const char *s, uint32_t *out)
{
    return parse_u32(s, out);
}

/* "status <id>"-style commands */
static int one_id(char **w, int n, cmd_kind_t kind, const char *usage, cmd_t *out,
                  char *err, size_t errlen)
{
    if (n != 2 || parse_id(w[1], &out->id) != 0) {
        snprintf(err, errlen, "[Client] Usage: %s", usage);
        return -1;
    }
    out->kind = kind;
    return 0;
}

static int parse_submit(char **w, int n, cmd_t *out, char *err, size_t errlen)
{
    m_submit_t *s = &out->submit;
    memset(s, 0, sizeof *s);
    if (n < 2 || w[1][0] == '-')
        goto usage;

    /* Binary: a path containing '/' is made absolute here with realpath(),
     * because the scheduler runs in a different working directory (and maybe
     * on another machine's view of the filesystem) and must be able to open
     * exactly this file. Bare names (no '/') are commands on the worker's PATH. */
    if (strchr(w[1], '/')) {
        char resolved[PATH_MAX];
        if (realpath(w[1], resolved) == NULL) {
            snprintf(err, errlen, "[Client] Error: %s: %s", w[1], strerror(errno));
            return -1;
        }
        if (strlen(resolved) >= sizeof s->path) {
            snprintf(err, errlen, "[Client] Error: %s: path too long", w[1]);
            return -1;
        }
        strlcpy_osn(s->path, resolved, sizeof s->path);
    } else {
        if (strlen(w[1]) >= sizeof s->path)
            goto usage;
        strlcpy_osn(s->path, w[1], sizeof s->path);
    }

    bool have_cores = false, have_ram = false, have_time = false, have_prio = false;
    for (int i = 2; i < n; i++) {
        const char *f = w[i];
        if (strcmp(f, "-preemptible") == 0) {     /* the only flag without a value */
            s->preemptible = 1;
            continue;
        }
        if (i + 1 >= n)
            goto usage;                           /* flag with a missing value */
        const char *v = w[++i];
        uint32_t x;
        if (strcmp(f, "-depends-on") == 0) {
            if (strlen(v) >= sizeof s->depends)
                goto usage;
            strlcpy_osn(s->depends, v, sizeof s->depends);   /* passed raw; the scheduler resolves it */
            continue;
        }
        if (parse_u32(v, &x) != 0)
            goto usage;
        if (strcmp(f, "-cores") == 0)      { s->cores = x;   have_cores = true; }
        else if (strcmp(f, "-ram") == 0)   { s->ram_mb = x;  have_ram = true; }
        else if (strcmp(f, "-time") == 0)  { s->time_s = x;  have_time = true; }
        else if (strcmp(f, "-prio") == 0)  { s->prio = x;    have_prio = true; }
        else if (strcmp(f, "-gpu") == 0)   { s->gpus = x; }
        else if (strcmp(f, "-group") == 0) { s->group = x; }
        else if (strcmp(f, "-every") == 0) { s->every_s = x; }
        else goto usage;                          /* unknown flag */
    }
    if (!have_cores || !have_ram || !have_time || !have_prio)
        goto usage;
    if (s->prio < 1 || s->prio > 3)
        goto usage;
    out->kind = CMD_SUBMIT;
    return 0;

usage:
    snprintf(err, errlen, "%s", SUBMIT_USAGE);
    return -1;
}

int parse_command(const char *line, cmd_t *out, char *err, size_t errlen)
{
    memset(out, 0, sizeof *out);
    if (err && errlen)
        err[0] = '\0';

    char buf[LINE_MAX_LEN];
    char *w[MAX_WORDS];
    int n = split_words(line, buf, sizeof buf, w);
    if (n < 0) {
        snprintf(err, errlen, "[Client] Error: too many words on one line.");
        return -1;
    }
    if (n == 0) {
        out->kind = CMD_NONE;
        return 0;
    }

    const char *c = w[0];
    if (strcmp(c, "nodes") == 0 || strcmp(c, "crons") == 0 || strcmp(c, "help") == 0) {
        if (n != 1) {
            snprintf(err, errlen, "[Client] Usage: %s", c);
            return -1;
        }
        out->kind = c[0] == 'n' ? CMD_NODES : c[0] == 'c' ? CMD_CRONS : CMD_HELP;
        return 0;
    }
    if (strcmp(c, "exit") == 0 || strcmp(c, "quit") == 0) {
        out->kind = CMD_EXIT;
        return 0;
    }
    if (strcmp(c, "status") == 0)
        return one_id(w, n, CMD_STATUS, "status <job_id>", out, err, errlen);
    if (strcmp(c, "cancel") == 0)
        return one_id(w, n, CMD_CANCEL, "cancel <job_id>", out, err, errlen);
    if (strcmp(c, "migrate") == 0)
        return one_id(w, n, CMD_MIGRATE, "migrate <job_id>", out, err, errlen);
    if (strcmp(c, "cancel-cron") == 0)
        return one_id(w, n, CMD_CANCEL_CRON, "cancel-cron <template_id>", out, err, errlen);
    if (strcmp(c, "logs") == 0) {
        if ((n == 2 || (n == 3 && strcmp(w[2], "-f") == 0)) && parse_id(w[1], &out->id) == 0) {
            out->kind = CMD_LOGS;
            out->follow = n == 3;
            return 0;
        }
        snprintf(err, errlen, "[Client] Usage: logs <job_id> [-f]");
        return -1;
    }
    if (strcmp(c, "submit") == 0)
        return parse_submit(w, n, out, err, errlen);

    snprintf(err, errlen, "[Client] Unknown command '%s'. Type 'help'.", c);
    return -1;
}

uint16_t cmd_msg_type(const cmd_t *c)
{
    switch (c->kind) {
    case CMD_NODES:       return MSG_C_NODES;
    case CMD_STATUS:      return MSG_C_STATUS;
    case CMD_SUBMIT:      return MSG_C_SUBMIT;
    case CMD_LOGS:        return MSG_C_LOGS;
    case CMD_CANCEL:      return MSG_C_CANCEL;
    case CMD_MIGRATE:     return MSG_C_MIGRATE;
    case CMD_CRONS:       return MSG_C_CRONS;
    case CMD_CANCEL_CRON: return MSG_C_CANCEL_CRON;
    default:              return 0;
    }
}

const char *cmd_help_text(void)
{
    return
        "  nodes                      show the workers and their free resources\n"
        "  status <job_id>            show one job\n"
        "  submit <binary> -cores N -ram MB -time S -prio 1-3 [-gpu N] [-preemptible]\n"
        "         [-group G] [-every S] [-depends-on 1,2,g3]   submit a job\n"
        "  logs <job_id> [-f]         show a job's output (-f: follow live, Ctrl+C stops)\n"
        "  cancel <job_id>            cancel a job\n"
        "  migrate <job_id>           move a running job to another worker\n"
        "  crons                      list cron templates\n"
        "  cancel-cron <template_id>  stop a cron template\n"
        "  help                       this list\n"
        "  exit | quit                leave the client (Ctrl+D works too)\n";
}

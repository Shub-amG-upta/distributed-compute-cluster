/* Parsing one line typed at "client> " into a request (Track A, A4).
 * A pure function (apart from realpath() on submit paths) so it is easy to
 * unit-test: tests/unit/test_cmdparse.c. */
#ifndef OSN_CMDPARSE_H
#define OSN_CMDPARSE_H
#include <stddef.h>
#include <stdint.h>
#include "protocol.h"

typedef enum {
    CMD_NONE = 0,     /* empty line: do nothing */
    CMD_NODES,
    CMD_STATUS,
    CMD_SUBMIT,
    CMD_LOGS,
    CMD_CANCEL,
    CMD_MIGRATE,
    CMD_CRONS,
    CMD_CANCEL_CRON,
    CMD_HELP,
    CMD_EXIT          /* exit | quit */
} cmd_kind_t;

typedef struct {
    cmd_kind_t kind;
    uint32_t   id;        /* status / logs / cancel / migrate / cancel-cron */
    uint8_t    follow;    /* logs -f */
    m_submit_t submit;    /* submit: ready to send as C_SUBMIT */
} cmd_t;

/* Returns 0 and fills *out, or -1 with the complete line to print in err
 * (e.g. "[Client] Usage: status <job_id>"; no trailing newline). */
int parse_command(const char *line, cmd_t *out, char *err, size_t errlen);

/* The MSG_C_* request for a command, or 0 for local commands (NONE/HELP/EXIT). */
uint16_t cmd_msg_type(const cmd_t *c);

/* Text printed by `help`: one line per command, each ending in '\n'. */
const char *cmd_help_text(void);

#define SUBMIT_USAGE "[Client] Usage: submit <binary> -cores N -ram MB -time S -prio 1-3 " \
                     "[-gpu N] [-preemptible] [-group G] [-every S] [-depends-on 1,2,g3]"

#endif /* OSN_CMDPARSE_H */

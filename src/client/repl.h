/* The interactive client: finding the scheduler, login, the poll() loop over
 * stdin + socket + SIGINT, and automatic reconnect (Track A, A4). */
#ifndef OSN_REPL_H
#define OSN_REPL_H
#include <stdbool.h>
#include <stdint.h>
#include "types.h"

typedef struct {
    bool     have_fallback;          /* <scheduler_ip> <scheduler_port> were given */
    char     fallback_ip[64];
    uint16_t fallback_port;
    uint16_t disc_port;              /* -discovery-port (default 9999) */
    bool     have_user;              /* -user given AND valid */
    char     user[USERNAME_MAX];
} client_cfg_t;

/* Spec §3: 1..31 characters from [A-Za-z0-9_.-]. */
bool username_ok(const char *u);

/* Runs the client until exit/quit/EOF. Returns the process exit code. */
int repl_run(const client_cfg_t *cfg);

#endif /* OSN_REPL_H */

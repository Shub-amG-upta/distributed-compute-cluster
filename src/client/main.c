/* ./client [<scheduler_ip> <scheduler_port>] [-user <username>] [-discovery-port <port>]
 * (Track A, A4) */
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include "net.h"
#include "repl.h"
#include "types.h"
#include "util.h"

static int usage(void)
{
    fprintf(stderr, "Usage: ./client [<scheduler_ip> <scheduler_port>] [-user <username>] "
                    "[-discovery-port <port>]\n");
    return 1;
}

static int parse_port(const char *s, uint16_t *out)
{
    uint32_t v;
    if (parse_u32(s, &v) != 0 || v < 1 || v > 65535)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

int main(int argc, char **argv)
{
    client_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.disc_port = DEFAULT_DISCOVERY_PORT;

    const char *pos[2];
    int npos = 0;
    const char *user = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-user") == 0 && i + 1 < argc) {
            user = argv[++i];
        } else if (strcmp(argv[i], "-discovery-port") == 0 && i + 1 < argc) {
            if (parse_port(argv[++i], &cfg.disc_port) != 0)
                return usage();
        } else if (argv[i][0] == '-' || npos == 2) {
            return usage();
        } else {
            pos[npos++] = argv[i];
        }
    }
    if (npos == 1)
        return usage();                     /* ip and port: both or neither */
    if (npos == 2) {
        struct in_addr a;
        if (inet_pton(AF_INET, pos[0], &a) != 1 || parse_port(pos[1], &cfg.fallback_port) != 0)
            return usage();
        strlcpy_osn(cfg.fallback_ip, pos[0], sizeof cfg.fallback_ip);
        cfg.have_fallback = true;
    }
    if (user) {
        if (username_ok(user)) {
            strlcpy_osn(cfg.user, user, sizeof cfg.user);
            cfg.have_user = true;
        } else {
            printf("Invalid username: use 1-31 letters, digits, '_', '-', '.'\n");
        }
    }

    /* A scheduler that vanishes mid-write would otherwise kill us with SIGPIPE;
     * ignored, write() fails with EPIPE and we reconnect. */
    ignore_sigpipe();
    return repl_run(&cfg);
}

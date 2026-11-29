/* ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <port>]   (Track A, A2) */
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "net.h"
#include "sched_api.h"
#include "server.h"
#include "types.h"
#include "util.h"

static void usage(void)
{
    fprintf(stderr, "Usage: ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <port>]\n");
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
    uint16_t port, disc_port = DEFAULT_DISCOVERY_PORT;
    sched_algo_t algo;

    if (argc != 3 && argc != 5) {
        usage();
        return 1;
    }
    if (parse_port(argv[1], &port) != 0) {
        usage();
        return 1;
    }
    if (strcmp(argv[2], "FIFO") == 0) {
        algo = ALGO_FIFO;
    } else if (strcmp(argv[2], "PRIORITY") == 0) {
        algo = ALGO_PRIORITY;
    } else {
        usage();
        return 1;
    }
    if (argc == 5 && (strcmp(argv[3], "-discovery-port") != 0 || parse_port(argv[4], &disc_port) != 0)) {
        usage();
        return 1;
    }

    log_set_component("SCHEDULER");
    /* A worker or client that vanishes mid-write would otherwise kill us with
     * SIGPIPE; ignored, write() fails with EPIPE and we close that connection. */
    ignore_sigpipe();
    sched_init(algo);
    return server_run(port, disc_port);
}

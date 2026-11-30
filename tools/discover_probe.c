/*
 * discover_probe — debug tool: run one discovery round, like a client would.
 *
 *   tools/discover_probe [-discovery-port P]      (default 9999)
 *
 * Prints "found <ip>:<port> in <ms> ms" and exits 0, or
 * "no reply after 3 attempts (<ms> ms)" and exits 1. Bad usage exits 2.
 */
#include "discovery.h"
#include "types.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

static int usage(void)
{
    fprintf(stderr, "Usage: tools/discover_probe [-discovery-port <port>]\n");
    return 2;
}

int main(int argc, char **argv)
{
    uint16_t disc_port = DEFAULT_DISCOVERY_PORT;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-discovery-port") == 0 && i + 1 < argc) {
            uint32_t v;
            if (parse_u32(argv[++i], &v) != 0 || v < 1 || v > 65535)
                return usage();
            disc_port = (uint16_t)v;
        } else {
            return usage();
        }
    }

    char ip[64] = "";
    uint16_t tcp_port = 0;
    int64_t t0 = now_ms();
    int rc = discovery_find(disc_port, "client", ip, &tcp_port);
    long long elapsed = (long long)(now_ms() - t0);

    if (rc == 0) {
        printf("found %s:%u in %lld ms\n", ip, (unsigned)tcp_port, elapsed);
        return 0;
    }
    printf("no reply after %d attempts (%lld ms)\n", DISCOVERY_ATTEMPTS, elapsed);
    return 1;
}

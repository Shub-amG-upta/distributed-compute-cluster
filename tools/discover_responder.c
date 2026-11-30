/*
 * discover_responder — test helper: answers discovery requests the way the
 * scheduler will, until killed. Useful before the real scheduler exists (A2).
 *
 *   tools/discover_responder <udp_port> <tcp_port>
 */
#include "discovery.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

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
    uint16_t udp_port, tcp_port;

    if (argc != 3 || parse_port(argv[1], &udp_port) != 0 || parse_port(argv[2], &tcp_port) != 0) {
        fprintf(stderr, "Usage: tools/discover_responder <udp_port> <tcp_port>\n");
        return 2;
    }

    log_set_component("SCHEDULER");
    int fd = discovery_responder_open(udp_port);
    if (fd < 0)
        return 1;
    log_line("Discovery responder listening on UDP port %u.", (unsigned)udp_port);

    /* Same shape as the scheduler's event loop: sleep in poll() until the
     * socket is readable, then answer everything that is queued. */
    for (;;) {
        struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
        int r = poll(&p, 1, -1);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "poll: %s\n", strerror(errno));
            return 1;
        }
        if (p.revents & POLLIN)
            discovery_responder_handle(fd, tcp_port);
    }
}

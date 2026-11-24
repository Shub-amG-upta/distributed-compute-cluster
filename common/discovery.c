/*
 * discovery.c — UDP scheduler discovery (spec §2C).
 *
 * Why UDP broadcast: a worker or client that has just started knows nothing
 * about the network. A datagram sent to the "limited broadcast" address
 * 255.255.255.255 is delivered to every host on the local subnet (it never
 * crosses a router), so the scheduler hears it without anyone configuring an IP.
 *
 * Why timeouts and retries: UDP gives no delivery guarantee. A request or its
 * reply may simply be dropped (busy Wi-Fi, a full socket buffer), and nobody
 * tells us. So the requester waits up to DISCOVERY_TIMEOUT_MS (2 s) for an
 * answer and tries DISCOVERY_ATTEMPTS (3) times in total before giving up and
 * letting the caller use its fallback address (decision 19: ~6 s worst case).
 *
 * Why the reply only carries a port: recvfrom() tells the requester the
 * sender's address. The source address of the reply IS the scheduler's IP on
 * the interface that reached us, so sending it in the payload would be
 * redundant (and could be wrong on a machine with several interfaces).
 *
 * Datagrams are plain ASCII with no NUL on the wire (docs/00-base.md §7.5).
 */
#include "discovery.h"

#include "log.h"
#include "net.h"
#include "types.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define DISC_REQ_PREFIX    "OSN_DISCOVER 1 "
#define DISC_REPLY_PREFIX  "OSN_SCHEDULER 1 "
#define DISC_MAX_DGRAM     512   /* far longer than any valid datagram */
#define DISC_MAX_TARGETS   32    /* 255.255.255.255 + per-interface + loopback */

/* ------------------------------------------------------------------------ */
/* parsing helpers                                                           */
/* ------------------------------------------------------------------------ */

/* Turn n received bytes into a C string. Returns -1 if the datagram contains
 * an embedded NUL (never valid). A single trailing "\n" or "\r\n" is dropped so
 * that hand-made probes like `echo OSN_DISCOVER 1 worker | nc -u ...` work. */
static int dgram_to_cstr(char *buf, size_t n)
{
    buf[n] = '\0';
    if (strlen(buf) != n)
        return -1;
    if (n > 0 && buf[n - 1] == '\n')
        buf[--n] = '\0';
    if (n > 0 && buf[n - 1] == '\r')
        buf[--n] = '\0';
    return 0;
}

/* Strict request parser: exactly "OSN_DISCOVER 1 worker" or "... client".
 * Returns the role string (static) or NULL for anything else. Other teams may
 * share our port range, so silently ignoring unknown datagrams matters. */
static const char *parse_request(const char *s)
{
    size_t plen = strlen(DISC_REQ_PREFIX);
    if (strncmp(s, DISC_REQ_PREFIX, plen) != 0)
        return NULL;
    const char *role = s + plen;
    if (strcmp(role, "worker") == 0)
        return "worker";
    if (strcmp(role, "client") == 0)
        return "client";
    return NULL;
}

/* Strict reply parser: "OSN_SCHEDULER 1 <port>" with 1 <= port <= 65535. */
static int parse_reply(const char *s, uint16_t *port_out)
{
    size_t plen = strlen(DISC_REPLY_PREFIX);
    uint32_t port;
    if (strncmp(s, DISC_REPLY_PREFIX, plen) != 0)
        return -1;
    if (parse_u32(s + plen, &port) != 0)   /* digits only, no sign, no spaces */
        return -1;
    if (port < 1 || port > 65535)
        return -1;
    *port_out = (uint16_t)port;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* responder (scheduler side)                                                */
/* ------------------------------------------------------------------------ */

static int responder_fail(int fd, const char *what)
{
    fprintf(stderr, "discovery: %s failed: %s\n", what, strerror(errno));
    close(fd);
    return -1;
}

int discovery_responder_open(uint16_t udp_port)
{
    int one = 1;
    struct sockaddr_in addr;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        fprintf(stderr, "discovery: socket failed: %s\n", strerror(errno));
        return -1;
    }

    /* SO_REUSEADDR: lets a restarted scheduler bind the port again immediately
     * instead of failing with "Address already in use". */
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0)
        return responder_fail(fd, "setsockopt(SO_REUSEADDR)");
#ifdef SO_REUSEPORT
    /* SO_REUSEPORT: on BSD/macOS, SO_REUSEADDR alone is not enough for a UDP
     * port to be re-bound while an old socket still exists (e.g. a scheduler
     * being restarted while its predecessor is exiting); REUSEPORT allows it.
     * Side effect: two schedulers on ONE machine could share the port; unicast
     * requests then go to only one of them, broadcasts reach both. */
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) < 0)
        return responder_fail(fd, "setsockopt(SO_REUSEPORT)");
#endif

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    /* INADDR_ANY: receive requests arriving on every interface, including
     * datagrams sent to 255.255.255.255 and to the subnet broadcast address. */
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(udp_port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0)
        return responder_fail(fd, "bind");

    /* Non-blocking: the scheduler's poll() loop must never sleep in recvfrom. */
    if (set_nonblock(fd) < 0)
        return responder_fail(fd, "set_nonblock");
    /* Close-on-exec: never leak this socket into anything we exec. */
    if (set_cloexec(fd) < 0)
        return responder_fail(fd, "set_cloexec");
    return fd;
}

void discovery_responder_handle(int fd, uint16_t tcp_port)
{
    char reply[64];
    int reply_len = snprintf(reply, sizeof reply, DISC_REPLY_PREFIX "%u", (unsigned)tcp_port);

    for (;;) {
        char buf[DISC_MAX_DGRAM + 1];
        struct sockaddr_storage from;
        socklen_t fromlen = sizeof from;

        /* One recvfrom() = one whole datagram (UDP keeps message boundaries).
         * A datagram longer than DISC_MAX_DGRAM is truncated, which is fine:
         * it can't be a valid request anyway. */
        ssize_t n = recvfrom(fd, buf, DISC_MAX_DGRAM, 0, (struct sockaddr *)&from, &fromlen);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;                       /* queue drained: back to poll() */
            log_line("Discovery: recvfrom failed: %s", strerror(errno));
            return;
        }
        if (from.ss_family != AF_INET)
            continue;
        if (dgram_to_cstr(buf, (size_t)n) != 0)
            continue;
        const char *role = parse_request(buf);
        if (role == NULL)
            continue;                         /* not ours: ignore silently */

        char peer[64];
        if (sockaddr_to_str(&from, peer, sizeof peer) < 0)
            strlcpy_osn(peer, "?", sizeof peer);

        /* Reply to the exact source address and port of the request: that is
         * the requester's own (ephemeral) socket, which is waiting in poll(). */
        ssize_t s;
        do {
            s = sendto(fd, reply, (size_t)reply_len, 0, (struct sockaddr *)&from, fromlen);
        } while (s < 0 && errno == EINTR);
        if (s < 0) {
            /* e.g. EAGAIN if the send buffer is full. Dropping is OK: the
             * requester will retry in at most DISCOVERY_TIMEOUT_MS. */
            log_line("Discovery request from %s (%s) -> reply failed: %s",
                     peer, role, strerror(errno));
            continue;
        }
        log_line("Discovery request from %s (%s) -> replied with TCP port %u",
                 peer, role, (unsigned)tcp_port);
    }
}

/* ------------------------------------------------------------------------ */
/* requester (worker / client side)                                          */
/* ------------------------------------------------------------------------ */

typedef struct {
    struct sockaddr_in addr[DISC_MAX_TARGETS];
    int n;
} targets_t;

static void add_target(targets_t *t, struct in_addr ip, uint16_t port)
{
    for (int i = 0; i < t->n; i++)
        if (t->addr[i].sin_addr.s_addr == ip.s_addr)
            return;                           /* de-duplicate */
    if (t->n >= DISC_MAX_TARGETS)
        return;
    struct sockaddr_in *a = &t->addr[t->n++];
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_addr = ip;
    a->sin_port = htons(port);
}

/* Where to send the request:
 *  1. 255.255.255.255 — every host on the local subnet;
 *  2. each interface's own subnet broadcast address (e.g. 192.168.43.255):
 *     on macOS 255.255.255.255 sometimes only leaves through the primary
 *     interface, so a hotspot on a secondary interface would never see it;
 *  3. 127.0.0.1 — so a scheduler on this same machine is always found, even
 *     where loopback doesn't receive broadcasts. */
static void build_targets(targets_t *t, uint16_t port)
{
    struct in_addr ip;
    struct ifaddrs *ifs = NULL;

    t->n = 0;
    ip.s_addr = htonl(INADDR_BROADCAST);
    add_target(t, ip, port);

    /* getifaddrs() lists every interface address; failure just means we fall
     * back to the limited broadcast + loopback targets. */
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *ifa = ifs; ifa != NULL; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET)
                continue;
            if (!(ifa->ifa_flags & IFF_UP) || !(ifa->ifa_flags & IFF_BROADCAST))
                continue;
            if (ifa->ifa_broadaddr == NULL || ifa->ifa_broadaddr->sa_family != AF_INET)
                continue;
            add_target(t, ((struct sockaddr_in *)(void *)ifa->ifa_broadaddr)->sin_addr, port);
        }
        freeifaddrs(ifs);
    }

    ip.s_addr = htonl(INADDR_LOOPBACK);
    add_target(t, ip, port);
}

static void send_to_all(int fd, const targets_t *t, const char *req, size_t len)
{
    for (int i = 0; i < t->n; i++) {
        ssize_t s;
        do {
            s = sendto(fd, req, len, 0, (const struct sockaddr *)&t->addr[i], sizeof t->addr[i]);
        } while (s < 0 && errno == EINTR);
        /* Per-target errors (ENETUNREACH with no default route, EHOSTUNREACH,
         * EADDRNOTAVAIL ...) are expected on some networks: ignore them. Even
         * if every send failed we still wait out the attempt, as the spec's
         * "wait 2 s, retry" describes, so the total timing stays predictable. */
        (void)s;
    }
}

/* Wait until `deadline` for one valid reply. 1 = found, 0 = timed out, -1 = error. */
static int wait_for_reply(int fd, int64_t deadline, char ip_out[64], uint16_t *port_out)
{
    for (;;) {
        /* Recompute the remaining time after every wake-up: an invalid reply
         * or EINTR must not extend the 2 s window. */
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0)
            return 0;

        struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
        int r = poll(&p, 1, (int)remaining);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            continue;                         /* loop re-checks the deadline */

        char buf[DISC_MAX_DGRAM + 1];
        struct sockaddr_in from;
        socklen_t fromlen = sizeof from;
        /* MSG_DONTWAIT: poll() said readable, but never risk sleeping here
         * (e.g. a datagram dropped for a bad checksum after poll returned). */
        ssize_t n = recvfrom(fd, buf, DISC_MAX_DGRAM, MSG_DONTWAIT,
                             (struct sockaddr *)&from, &fromlen);
        if (n < 0)
            continue;                         /* EAGAIN/EINTR/ICMP noise: keep waiting */
        if (fromlen < (socklen_t)sizeof from || from.sin_family != AF_INET)
            continue;
        if (dgram_to_cstr(buf, (size_t)n) != 0)
            continue;
        uint16_t port;
        if (parse_reply(buf, &port) != 0)
            continue;                         /* malformed: ignore, keep waiting */

        /* The scheduler's IP is simply where the reply came from. */
        if (inet_ntop(AF_INET, &from.sin_addr, ip_out, 64) == NULL)
            continue;
        *port_out = port;
        return 1;
    }
}

int discovery_find(uint16_t udp_port, const char *role, char ip_out[64], uint16_t *port_out)
{
    int one = 1;
    struct sockaddr_in local;
    targets_t targets;
    char req[64];

    if (role == NULL || ip_out == NULL || port_out == NULL)
        return -1;
    if (strcmp(role, "worker") != 0 && strcmp(role, "client") != 0)
        return -1;
    int req_len = snprintf(req, sizeof req, DISC_REQ_PREFIX "%s", role);

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    /* SO_BROADCAST: without it the kernel refuses sendto() to a broadcast
     * address with EACCES — a safety catch against accidental broadcasts. */
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one) < 0 || set_cloexec(fd) < 0) {
        close(fd);
        return -1;
    }
    /* Port 0 = let the kernel pick an ephemeral port. The responder replies
     * to whatever source port our request carried. */
    memset(&local, 0, sizeof local);
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(0);
    if (bind(fd, (struct sockaddr *)&local, sizeof local) < 0) {
        close(fd);
        return -1;
    }

    build_targets(&targets, udp_port);

    for (int attempt = 0; attempt < DISCOVERY_ATTEMPTS; attempt++) {
        send_to_all(fd, &targets, req, (size_t)req_len);
        int r = wait_for_reply(fd, now_ms() + DISCOVERY_TIMEOUT_MS, ip_out, port_out);
        if (r == 1) {
            close(fd);
            return 0;
        }
        if (r < 0)
            break;
    }
    close(fd);
    return -1;
}

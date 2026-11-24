/*
 * test_discovery.c — UDP discovery (A1, spec §2C).
 *
 *  1. A forked responder on UDP 19999 advertising TCP 8123 is found.
 *  2. The exact reply format, and garbage requests get no reply.
 *  3. After a burst of garbage the responder still answers.
 *  4. With nobody on UDP 19998, discovery gives up after 3 x 2 s (5.5–7.5 s).
 *
 * Takes about 7 s because of test 4.
 */
#include "check.h"

#include "discovery.h"
#include "log.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define T_UDP_PORT    19999
#define T_TCP_PORT    8123
#define T_NOBODY_PORT 19998

/* Bind the responder socket BEFORE forking, so there is no race where the
 * parent's first request arrives before the child has bound the port. */
static pid_t start_responder(uint16_t udp_port, uint16_t tcp_port)
{
    int fd = discovery_responder_open(udp_port);
    if (fd < 0)
        return -1;
    fflush(stdout);                       /* don't duplicate buffered output */
    pid_t pid = fork();
    if (pid < 0) {
        close(fd);
        return -1;
    }
    if (pid == 0) {
        for (;;) {
            struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
            int r = poll(&p, 1, -1);
            if (r < 0 && errno != EINTR)
                _exit(1);
            if (r > 0)
                discovery_responder_handle(fd, tcp_port);
        }
    }
    close(fd);                            /* the child owns it now */
    return pid;
}

static void send_raw(int fd, uint16_t port, const void *data, size_t len)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(port);
    if (sendto(fd, data, len, 0, (struct sockaddr *)&to, sizeof to) < 0)
        perror("sendto");
}

/* Receive one datagram within timeout_ms; returns its length or -1. */
static ssize_t recv_within(int fd, char *buf, size_t cap, int timeout_ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
    if (poll(&p, 1, timeout_ms) <= 0)
        return -1;
    ssize_t n = recv(fd, buf, cap - 1, 0);
    if (n >= 0)
        buf[n] = '\0';
    return n;
}

static int udp_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(0);
    if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void test_found(void)
{
    char ip[64] = "";
    uint16_t port = 0;
    int64_t t0 = now_ms();
    int rc = discovery_find(T_UDP_PORT, "worker", ip, &port);
    int64_t dt = now_ms() - t0;
    CHECK(rc == 0);
    CHECK(port == T_TCP_PORT);
    CHECK(ip[0] != '\0');
    CHECK(dt < 1500);                     /* answered within the first attempt */
    printf("  found %s:%u in %lld ms\n", ip, (unsigned)port, (long long)dt);
}

static void test_reply_format_and_garbage(void)
{
    char buf[600];
    int fd = udp_socket();
    CHECK(fd >= 0);
    if (fd < 0)
        return;

    /* A valid request gets exactly the spec reply. */
    const char *req = "OSN_DISCOVER 1 client";
    send_raw(fd, T_UDP_PORT, req, strlen(req));
    ssize_t n = recv_within(fd, buf, sizeof buf, 1000);
    CHECK(n > 0);
    CHECK(n > 0 && strcmp(buf, "OSN_SCHEDULER 1 8123") == 0);

    /* Garbage of every kind: wrong magic, wrong version, wrong role, a role
     * with a suffix, an empty datagram, an embedded NUL, an oversized datagram. */
    static const char *bad[] = {
        "GARBAGEGARBAGE!!", "OSN_DISCOVER 2 worker", "OSN_DISCOVER 1 admin",
        "OSN_DISCOVER 1 workerX", "OSN_DISCOVER 1  worker", "osn_discover 1 worker",
        "OSN_SCHEDULER 1 8123", "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        send_raw(fd, T_UDP_PORT, bad[i], strlen(bad[i]));
    send_raw(fd, T_UDP_PORT, "OSN_DISCOVER 1 worker\0x", 23);
    char big[1000];
    memset(big, 'A', sizeof big);
    memcpy(big, "OSN_DISCOVER 1 worker", 21);
    send_raw(fd, T_UDP_PORT, big, sizeof big);

    n = recv_within(fd, buf, sizeof buf, 400);
    CHECK(n < 0);                         /* none of them got an answer */
    if (n >= 0)
        printf("  unexpected reply to garbage: '%s'\n", buf);
    close(fd);
}

static void test_still_alive(pid_t child)
{
    char ip[64] = "";
    uint16_t port = 0;
    CHECK(waitpid(child, NULL, WNOHANG) == 0);   /* responder didn't crash */
    CHECK(discovery_find(T_UDP_PORT, "client", ip, &port) == 0);
    CHECK(port == T_TCP_PORT);
}

static void test_bad_args(void)
{
    char ip[64];
    uint16_t port;
    CHECK(discovery_find(T_UDP_PORT, "admin", ip, &port) == -1);
    CHECK(discovery_find(T_UDP_PORT, NULL, ip, &port) == -1);
}

static void test_timeout(void)
{
    char ip[64] = "";
    uint16_t port = 0;
    int64_t t0 = now_ms();
    int rc = discovery_find(T_NOBODY_PORT, "worker", ip, &port);
    int64_t dt = now_ms() - t0;
    CHECK(rc == -1);
    CHECK(dt >= 5500 && dt <= 7500);
    printf("  no reply after %lld ms (expected ~6000)\n", (long long)dt);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    log_set_component("SCHEDULER");

    pid_t child = start_responder(T_UDP_PORT, T_TCP_PORT);
    CHECK(child > 0);
    if (child > 0) {
        printf("test_found\n");
        test_found();
        printf("test_reply_format_and_garbage\n");
        test_reply_format_and_garbage();
        printf("test_still_alive\n");
        test_still_alive(child);
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    printf("test_bad_args\n");
    test_bad_args();
    printf("test_timeout (takes ~6 s)\n");
    test_timeout();
    return CHECK_SUMMARY();
}

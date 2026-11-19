#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ? -1 : 0;
}

static int set_block(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) < 0 ? -1 : 0;
}

int set_cloexec(int fd)
{
    /* FD_CLOEXEC: the fd is closed automatically in a child that calls exec(),
     * so jobs never inherit the scheduler connection or our pipes. */
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0 ? -1 : 0;
}

int tcp_listen(uint16_t port, int backlog)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    /* SO_REUSEADDR: allow bind() even while old connections on this port are in
     * TIME_WAIT, so a restarted scheduler can listen again immediately. */
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0)
        goto fail;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0)
        goto fail;
    if (listen(fd, backlog) < 0)
        goto fail;
    set_cloexec(fd);
    return fd;
fail:;
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

int tcp_connect(const char *ip, uint16_t port, int timeout_ms)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    set_cloexec(fd);

    /* A blocking connect() can hang for a minute or more on an unreachable host.
     * Instead: start it non-blocking, then poll() for writability with our own timeout. */
    if (set_nonblock(fd) < 0)
        goto fail;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        if (errno != EINPROGRESS)
            goto fail;
        struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int r;
        do {
            r = poll(&p, 1, timeout_ms);
        } while (r < 0 && errno == EINTR);
        if (r == 0) {
            errno = ETIMEDOUT;
            goto fail;
        }
        if (r < 0)
            goto fail;
        /* Writable does not mean success: SO_ERROR holds the connect() result. */
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
            goto fail;
        if (err != 0) {
            errno = err;
            goto fail;
        }
    }
    if (set_block(fd) < 0)
        goto fail;
    return fd;
fail:;
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

void ignore_sigpipe(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPIPE, &sa, NULL);
}

int self_pipe_init(int fds[2])
{
    /* pipe2() is Linux-only; pipe() + fcntl() works on Linux and macOS. */
    if (pipe(fds) < 0)
        return -1;
    for (int i = 0; i < 2; i++) {
        if (set_nonblock(fds[i]) < 0 || set_cloexec(fds[i]) < 0) {
            close(fds[0]);
            close(fds[1]);
            return -1;
        }
    }
    return 0;
}

void self_pipe_notify(int wfd, uint8_t sig)
{
    /* Called from signal handlers: write() is async-signal-safe; printf is not.
     * Save/restore errno so the interrupted code doesn't see a changed errno.
     * If the pipe is full (EAGAIN) a wake-up is already pending, which is enough. */
    int saved = errno;
    ssize_t r = write(wfd, &sig, 1);
    (void)r;
    errno = saved;
}

int sockaddr_to_str(const void *sa, char *buf, size_t n)
{
    const struct sockaddr *s = sa;
    char ip[INET6_ADDRSTRLEN];
    if (s->sa_family == AF_INET) {
        const struct sockaddr_in *in = sa;
        if (!inet_ntop(AF_INET, &in->sin_addr, ip, sizeof ip))
            return -1;
        snprintf(buf, n, "%s:%u", ip, (unsigned)ntohs(in->sin_port));
        return 0;
    }
    if (s->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = sa;
        if (!inet_ntop(AF_INET6, &in6->sin6_addr, ip, sizeof ip))
            return -1;
        snprintf(buf, n, "[%s]:%u", ip, (unsigned)ntohs(in6->sin6_port));
        return 0;
    }
    snprintf(buf, n, "?");
    return -1;
}

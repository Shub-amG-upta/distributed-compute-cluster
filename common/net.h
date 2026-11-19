/* Socket and fd helpers shared by scheduler, worker and client. */
#ifndef OSN_NET_H
#define OSN_NET_H
#include <stddef.h>
#include <stdint.h>

/* Listening TCP socket on INADDR_ANY:port with SO_REUSEADDR. Returns fd or -1. */
int tcp_listen(uint16_t port, int backlog);

/* Connect to ip:port, giving up after timeout_ms. Returns a BLOCKING fd or -1 (errno set). */
int tcp_connect(const char *ip, uint16_t port, int timeout_ms);

int set_nonblock(int fd);   /* 0 / -1 */
int set_cloexec(int fd);    /* 0 / -1 */

/* Writing to a socket whose peer is gone raises SIGPIPE, which kills the process
 * by default. Ignore it; write() then fails with EPIPE, which we handle. */
void ignore_sigpipe(void);

/* Self-pipe trick: a signal handler writes 1 byte into fds[1]; the poll() loop
 * watches fds[0]. Both ends are non-blocking and close-on-exec. 0 / -1. */
int  self_pipe_init(int fds[2]);
void self_pipe_notify(int wfd, uint8_t sig);   /* async-signal-safe */

/* "a.b.c.d:port" for a struct sockaddr_in/_in6. Returns 0 / -1. */
int sockaddr_to_str(const void *sa, char *buf, size_t n);

#endif

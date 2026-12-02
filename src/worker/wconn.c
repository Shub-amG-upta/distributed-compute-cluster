/* Connection to the scheduler (docs/00-base.md §7.6 "Worker registration").
 *
 * Registration is done with BLOCKING I/O on purpose: until the scheduler has
 * acknowledged us there is nothing else for the worker to do, and a blocking
 * exchange with a timeout is much easier to read than a state machine. Right
 * after registration the socket switches to non-blocking and is driven by the
 * poll() loop in main.c. */
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "wconn.h"
#include "cache.h"
#include "ckpt.h"
#include "discovery.h"
#include "jobs.h"
#include "log.h"
#include "msg.h"
#include "net.h"
#include "util.h"
#include "wjobs.h"
#include "worker.h"

#define CONNECT_TIMEOUT_MS   3000
#define REGISTER_TIMEOUT_S   5

static int     g_fd = -1;          /* blocking fd between connect and register */
static conn_t  g_conn = { .fd = -1 };
static bool    g_connected = false; /* true once registered and g_conn is live */
static int32_t g_wid = -1;

int wconn_find_and_connect(bool at_startup)
{
    char ip[64];
    uint16_t port = 0;

    /* 1. UDP discovery (A1's discovery_find): broadcast "OSN_DISCOVER 1 worker",
     *    up to 3 attempts of 2 s each. The scheduler's reply carries only its TCP
     *    port; its IP is the SOURCE address of the reply datagram. */
    log_line("Looking for scheduler via UDP discovery (port %u)...", (unsigned)g_cfg.discovery_port);
    if (discovery_find(g_cfg.discovery_port, "worker", ip, &port) == 0) {
        log_line("Scheduler found at %s:%u.", ip, (unsigned)port);
    } else if (g_cfg.fallback_ip[0] != '\0') {
        /* 2. Nobody answered (other subnet, broadcast blocked on campus Wi-Fi...):
         *    use the address from the command line. */
        strlcpy_osn(ip, g_cfg.fallback_ip, sizeof ip);
        port = g_cfg.fallback_port;
        log_line("No discovery reply, using fallback %s:%u.", ip, (unsigned)port);
    } else {
        log_line("Error: no scheduler found via UDP discovery and no fallback address given.");
        if (at_startup)
            exit(1);
        return -1;
    }

    log_line("Connecting to scheduler at %s:%u...", ip, (unsigned)port);
    /* tcp_connect gives up after the timeout instead of hanging for a minute on
     * an unreachable host; it returns a blocking fd. */
    int fd = tcp_connect(ip, port, CONNECT_TIMEOUT_MS);
    if (fd < 0) {
        log_line("Could not connect to %s:%u: %s", ip, (unsigned)port, strerror(errno));
        return -1;
    }
    g_fd = fd;
    return 0;
}

static void close_blocking_fd(void)
{
    if (g_fd >= 0)
        close(g_fd);
    g_fd = -1;
}

/* SO_RCVTIMEO makes a blocking read() fail with EAGAIN after the timeout, so a
 * scheduler that accepts but never answers cannot hang the worker forever.
 * tv = {0, 0} switches the timeout off again. */
static int set_recv_timeout(int fd, int seconds)
{
    struct timeval tv = { .tv_sec = seconds, .tv_usec = 0 };
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

/* Read frames until S_REGISTER_ACK. Returns the id, or -1. */
static int32_t wait_for_ack(void)
{
    uint16_t type;
    uint8_t *payload = NULL;
    uint32_t len = 0;
    int r = frame_read_blocking(g_fd, &type, &payload, &len);
    if (r == 0) {
        log_line("Scheduler closed the connection during registration");
        return -1;
    }
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            log_line("No registration reply within %d s", REGISTER_TIMEOUT_S);
        else
            log_line("Registration failed: %s", strerror(errno));
        return -1;
    }
    int32_t id = -1;
    m_register_ack_t ack;
    if (type != MSG_S_REGISTER_ACK) {
        log_line("Registration failed: expected S_REGISTER_ACK, got %s", msg_type_name(type));
    } else if (msg_decode(type, payload, len, &ack) < 0) {
        log_line("Registration failed: malformed S_REGISTER_ACK");
    } else if (ack.worker_id == 0 || ack.worker_id > INT32_MAX) {
        log_line("Registration failed: invalid worker id %u", ack.worker_id);
    } else {
        id = (int32_t)ack.worker_id;
    }
    free(payload);
    return id;
}

int32_t wconn_register(void)
{
    if (g_fd < 0)
        return -1;

    m_register_t reg;
    memset(&reg, 0, sizeof reg);
    reg.cores = g_cfg.cores;
    reg.ram_mb = g_cfg.ram_mb;
    reg.gpus = g_cfg.gpus;
    /* gethostname may not NUL-terminate when the name is truncated. */
    if (gethostname(reg.hostname, sizeof reg.hostname) < 0)
        strlcpy_osn(reg.hostname, "unknown", sizeof reg.hostname);
    reg.hostname[sizeof reg.hostname - 1] = '\0';

    if (msg_send_blocking(g_fd, MSG_W_REGISTER, &reg) < 0) {
        log_line("Registration failed: could not send W_REGISTER: %s", strerror(errno));
        close_blocking_fd();
        return -1;
    }
    if (set_recv_timeout(g_fd, REGISTER_TIMEOUT_S) < 0) {
        log_line("setsockopt(SO_RCVTIMEO): %s", strerror(errno));
        close_blocking_fd();
        return -1;
    }
    int32_t id = wait_for_ack();
    if (id < 0 || set_recv_timeout(g_fd, 0) < 0) {
        close_blocking_fd();
        return -1;
    }

    /* From here on the poll() loop owns the socket: a non-blocking fd means a
     * read/write never stalls the loop (docs/00-base.md §1). */
    if (set_nonblock(g_fd) < 0) {
        log_line("set_nonblock: %s", strerror(errno));
        close_blocking_fd();
        return -1;
    }
    conn_init(&g_conn, g_fd);
    g_fd = -1;                          /* now owned by g_conn */
    g_connected = true;
    g_wid = id;

    log_set_worker_id(id);
    log_line("Registered successfully. ID: %d. Capacity: %u Cores, %uMB RAM, %u GPU.",
             (int)id, g_cfg.cores, g_cfg.ram_mb, g_cfg.gpus);
    log_line("Heartbeat active. Waiting for jobs...");

    /* Spec §13: "A worker restarts: once it reconnects, it scans its cache folder
     * and tells the scheduler" which binaries it has (W_CACHE_INV). */
    cache_send_inventory();
    return id;
}

int wconn_send(uint16_t type, const void *msg)
{
    if (!g_connected)
        return -1;
    if (msg_queue(&g_conn, type, msg) < 0) {
        log_line("Could not encode %s", msg_type_name(type));
        return -1;
    }
    return 0;
}

bool wconn_connected(void)
{
    return g_connected;
}

int32_t wconn_worker_id(void)
{
    return g_wid;
}

conn_t *wconn_conn(void)
{
    return g_connected ? &g_conn : NULL;
}

void wconn_close(void)
{
    if (g_connected)
        conn_close(&g_conn);            /* closes the fd and frees both buffers */
    g_connected = false;
    close_blocking_fd();
    g_wid = -1;
}

int wconn_flush_blocking(int timeout_ms)
{
    if (!g_connected)
        return -1;
    int64_t end = now_ms() + timeout_ms;
    while (conn_pending(&g_conn) > 0) {
        if (conn_flush(&g_conn) < 0)
            return -1;
        if (conn_pending(&g_conn) == 0)
            break;
        int64_t left = end - now_ms();
        if (left <= 0)
            return -1;
        struct pollfd p = { .fd = g_conn.fd, .events = POLLOUT, .revents = 0 };
        if (poll(&p, 1, (int)left) < 0 && errno != EINTR)
            return -1;
    }
    return 0;
}

void wconn_on_disconnect(void)
{
    log_line("Lost connection to scheduler; killing %d running job(s) and re-registering",
             wjob_count_active());
    /* Our jobs belong to a worker id the scheduler will declare DEAD and rescue
     * elsewhere. Letting them keep running would make them run twice, so they
     * die here, and we do NOT report them (decision 7). */
    jobs_kill_all_silently();
    cache_abort_transfer();             /* a half-received binary is useless now */
    ckpt_clear_pending();               /* and so are checkpoints for jobs we never started */
    wconn_close();
    log_set_worker_id(-1);              /* back to "[WORKER]" until a new id */
}

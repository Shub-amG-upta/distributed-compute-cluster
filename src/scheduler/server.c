/*
 * server.c — the scheduler's event loop, connection table and worker-frame
 * dispatch (Track A, A2). Also implements the out_* functions Track B calls.
 *
 * WHY THIS DESIGN SATISFIES SPEC §4A ("thread-safe queue", "never blocks")
 * ------------------------------------------------------------------------
 * - One thread does everything. It sleeps in poll() until some fd is ready
 *   (a new connection, a discovery datagram, bytes from a worker/client, a
 *   socket that can take more output, a signal) or the next 100 ms tick is due.
 * - The job queue lives in Track B's tables and is touched ONLY by this thread.
 *   That is "thread-safe by confinement": with no second thread there is no
 *   concurrent access, so there is nothing for a mutex to protect.
 * - No call inside the loop blocks: every socket is O_NONBLOCK; reads stop at
 *   EAGAIN; writes go into a per-connection output buffer (conn_t.tx) that is
 *   flushed only while the kernel accepts bytes, and we ask for POLLOUT to
 *   finish the rest later. A peer that stops reading therefore costs memory,
 *   never time.
 * - A scheduling pass (sched_tick) is pure in-memory work. Because it never
 *   waits on I/O, a `status` or `nodes` request is answered in the same loop
 *   iteration in which its bytes are read: it can never be stuck behind a pass.
 * - Binaries are streamed by transfer.c in 64 KB chunks, only while the worker's
 *   output buffer is below 256 KB, so even a 30 MB transfer costs each loop
 *   iteration just a few chunks.
 */
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include "clients.h"
#include "cron.h"
#include "deps.h"
#include "discovery.h"
#include "log.h"
#include "logbuf.h"
#include "msg.h"
#include "names.h"
#include "net.h"
#include "protocol.h"
#include "sched_api.h"
#include "transfer.h"
#include "util.h"

/* ------------------------------------------------------------------ table */

typedef enum { ROLE_UNKNOWN = 0, ROLE_WORKER, ROLE_CLIENT } role_t;

typedef struct {
    bool    used;      /* slot holds a connection (possibly dead, awaiting reap) */
    int     id;        /* conn id: increasing, never reused */
    conn_t  c;         /* fd + rx/tx buffers (common/wire.h) */
    role_t  role;      /* decided by the first frame */
    int32_t wid;       /* worker id once registered, else -1 */
    char    peer[64];  /* "ip:port" */
    bool    closing;   /* W_BYE received: close once tx is flushed */
    bool    dead;      /* logically closed; fd + buffers are freed by reap_dead() */
} slot_t;

static slot_t g_slots[SERVER_MAX_CONNS];
static int    g_next_conn_id = 1;

static int    g_listen_fd = -1;
static int    g_udp_fd    = -1;
static int    g_sig_pipe[2] = { -1, -1 };
static int    g_spare_fd  = -1;     /* reserved fd for the EMFILE trick in accept_all() */
static uint16_t g_tcp_port;

static slot_t *find_slot(int conn_id)
{
    if (conn_id <= 0)
        return NULL;
    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        slot_t *s = &g_slots[i];
        if (s->used && !s->dead && s->id == conn_id)
            return s;
    }
    return NULL;
}

/* A slot pointer stays valid for the whole loop iteration (slots are only freed
 * in reap_dead()), but the connection in it may have been closed by a callback.
 * Check this after anything that can call out of this file. */
static bool slot_alive(const slot_t *s, int id)
{
    return s->used && !s->dead && s->id == id;
}

/*
 * Mark a connection closed. `notify` = tell the owner of its role
 * (Track B for a worker, clients.c for a client). The fd itself is closed in
 * reap_dead() at the end of the loop iteration: we may be in the middle of
 * dispatching a frame whose payload points into this connection's rx buffer,
 * and closing the fd early could let accept() reuse the same fd number while
 * this iteration's pollfd array still refers to the old one.
 */
static void close_slot(slot_t *s, bool notify, const char *why)
{
    if (!s->used || s->dead)
        return;
    s->dead = true;                     /* first, so callbacks cannot close it twice */
    if (s->role == ROLE_WORKER && s->wid >= 0) {
        log_line("Worker %d connection closed (%s).", (int)s->wid, why);
        xfer_drop_worker(s->wid);       /* abandon queued items / a half-sent binary */
        if (notify)
            sched_worker_conn_closed(s->wid);
    } else if (s->role == ROLE_CLIENT) {
        if (notify)
            clients_on_close(s->id);
    }
}

static void reap_dead(void)
{
    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        slot_t *s = &g_slots[i];
        if (s->used && s->dead) {
            conn_close(&s->c);          /* close(fd) + free rx/tx */
            memset(s, 0, sizeof *s);
        }
    }
}

static void protocol_error(slot_t *s, const char *why)
{
    log_line("Protocol error from %s; closing (%s)", s->peer, why);
    close_slot(s, true, "protocol error");
}

/* ------------------------------------------------------------- public API */

int server_send(int conn_id, uint16_t type, const void *msg)
{
    slot_t *s = find_slot(conn_id);
    if (!s)
        return -1;
    if (msg_queue(&s->c, type, msg) < 0) {
        log_line("Could not encode %s for %s", msg_type_name(type), s->peer);
        return -1;
    }
    return 0;
}

int server_send_frame(int conn_id, uint16_t type, const void *payload, uint32_t len)
{
    slot_t *s = find_slot(conn_id);
    if (!s)
        return -1;
    return conn_send(&s->c, type, payload, len);
}

size_t server_pending(int conn_id)
{
    slot_t *s = find_slot(conn_id);
    return s ? conn_pending(&s->c) : 0;
}

int server_worker_conn(int32_t wid)
{
    if (wid < 0)
        return -1;
    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        slot_t *s = &g_slots[i];
        if (s->used && !s->dead && s->role == ROLE_WORKER && s->wid == wid)
            return s->id;
    }
    return -1;
}

const char *server_peer(int conn_id)
{
    slot_t *s = find_slot(conn_id);
    return s ? s->peer : "?";
}

void server_close(int conn_id)
{
    slot_t *s = find_slot(conn_id);
    if (s)
        close_slot(s, true, "closed by scheduler");
}

void server_protocol_error(int conn_id, const char *why)
{
    slot_t *s = find_slot(conn_id);
    if (s)
        protocol_error(s, why);
}

/* ------------------------------------------------- out_* (called by Track B) */

void out_start_job(int32_t wid, const job_t *job, bool worker_has_binary)
{
    if (server_worker_conn(wid) < 0) {
        log_line("Job %u: Worker %d has no open connection; start not sent", job->id, (int)wid);
        return;
    }

    /* Order (spec "Order of Scheduling Decisions — after a worker is chosen"):
     * checkpoint, then binary, then START_JOB, all through the worker's FIFO
     * queue so a long transfer can never be overtaken. */
    if (job->ckpt_len > 0) {
        m_ckpt_put_t ck = { .job_id = job->id, .seq = job->ckpt_seq,
                            .data = job->ckpt, .len = job->ckpt_len };
        xfer_enqueue_msg(wid, MSG_S_CKPT_PUT, &ck);
    }

    if (!job->is_bare && !worker_has_binary)
        xfer_enqueue_file(wid, job->id, job->spec.path, job->spec.path, job->hash, job->name,
                          job->bin_size);
    else if (!job->is_bare)
        log_line("Job %u: %s already cached (sha256 %.8s...) on Worker %d, not sending",
                 job->id, job->spec.path, job->hash, (int)wid);

    m_start_job_t st;
    memset(&st, 0, sizeof st);
    st.job_id  = job->id;
    st.attempt = job->attempt;
    strlcpy_osn(st.cmd, job->is_bare ? job->spec.path : job->name, sizeof st.cmd);
    strlcpy_osn(st.hash, job->hash, sizeof st.hash);
    st.cores   = job->spec.cores;
    st.ram_mb  = job->spec.ram_mb;
    st.time_s  = job->spec.time_s;
    st.gpus    = job->spec.gpus;
    st.has_ckpt = job->ckpt_len > 0 ? 1 : 0;
    xfer_enqueue_msg(wid, MSG_S_START_JOB, &st);
    xfer_pump(wid);                     /* start sending now; the loop continues it */
}

void out_kill_job(int32_t wid, uint32_t job_id, kill_reason_t why)
{
    if (server_worker_conn(wid) < 0) {
        log_line("Job %u: Worker %d has no open connection; kill not sent", job_id, (int)wid);
        return;
    }
    /* Through the same queue as START_JOB, so a kill can never overtake the
     * start it refers to. The price: a kill may wait behind a binary transfer
     * that is still streaming to that worker. */
    m_kill_job_t k = { .job_id = job_id, .reason = (uint8_t)why };
    xfer_enqueue_msg(wid, MSG_S_KILL_JOB, &k);
    xfer_pump(wid);
}

void out_disconnect_worker(int32_t wid)
{
    int cid = server_worker_conn(wid);
    slot_t *s = find_slot(cid);
    if (!s)
        return;
    /* notify = false: Track B asked for this (worker is DEAD). Calling
     * sched_worker_conn_closed() now would re-enter Track B from inside itself. */
    close_slot(s, false, "disconnected by scheduler");
}

/* ------------------------------------------------------- worker dispatch */

/* Large decoded structs live in static storage, not on the stack:
 * m_cache_inv_t alone is ~66 KB. Safe because there is only one thread. */
static m_heartbeat_t g_hb;
static m_cache_inv_t g_inv;

static void worker_register(slot_t *s, const uint8_t *p, uint32_t len)
{
    m_register_t reg;
    if (msg_decode(MSG_W_REGISTER, p, len, &reg) < 0) {
        protocol_error(s, "bad W_REGISTER payload");
        return;
    }
    s->role = ROLE_WORKER;
    int32_t wid = sched_worker_register(s->id, &reg);
    if (wid < 0) {
        log_line("Worker registration from %s refused; closing", s->peer);
        close_slot(s, false, "registration refused");
        return;
    }
    s->wid = wid;

    m_register_ack_t ack = { .worker_id = (uint32_t)wid };
    server_send(s->id, MSG_S_REGISTER_ACK, &ack);

    /* Log what the scheduler will actually use (Track B fills the record from reg). */
    const worker_t *w = sched_worker(wid);
    log_line("Worker %d connected. Cores: %u, RAM: %uMB, GPU: %u", (int)wid,
             w ? w->cores : reg.cores, w ? w->ram_mb : reg.ram_mb, w ? w->gpus : reg.gpus);
}

static void dispatch_worker(slot_t *s, uint16_t type, const uint8_t *p, uint32_t len)
{
    int32_t wid = s->wid;
    switch (type) {
    case MSG_W_HEARTBEAT:
        if (msg_decode(type, p, len, &g_hb) < 0) break;
        sched_worker_heartbeat(wid, &g_hb);
        return;
    case MSG_W_CACHE_INV:
        if (msg_decode(type, p, len, &g_inv) < 0) break;
        sched_worker_cache_inventory(wid, &g_inv);
        return;
    case MSG_W_JOB_STARTED: {
        m_job_started_t m;
        if (msg_decode(type, p, len, &m) < 0) break;
        sched_job_started(wid, m.job_id, m.pid);
        return;
    }
    case MSG_W_JOB_OUTPUT: {
        m_job_output_t m;
        if (msg_decode(type, p, len, &m) < 0) break;
        /* Output never goes through Track B: only Track A keeps logs. */
        if (sched_job(m.job_id) != NULL)
            logbuf_append(m.job_id, m.data, m.len);
        return;
    }
    case MSG_W_JOB_DONE: {
        m_job_done_t m;
        if (msg_decode(type, p, len, &m) < 0) break;
        sched_job_done(wid, &m);
        return;
    }
    case MSG_W_CHECKPOINT: {
        m_checkpoint_t m;
        if (msg_decode(type, p, len, &m) < 0) break;
        sched_job_checkpoint(wid, m.job_id, m.data, m.len);   /* B copies the blob */
        return;
    }
    case MSG_W_CACHE_MISS: {
        m_cache_miss_t m;
        if (msg_decode(type, p, len, &m) < 0) break;
        sched_worker_cache_miss(wid, m.job_id, m.hash);
        return;
    }
    case MSG_W_DRAIN:
        if (msg_decode(type, p, len, NULL) < 0) break;
        sched_worker_draining(wid);
        return;
    case MSG_W_BYE: {
        m_bye_t m;
        if (msg_decode(type, p, len, &m) < 0) break;
        s->closing = true;      /* close after our queued output is flushed */
        return;
    }
    case MSG_W_REGISTER:
        protocol_error(s, "second W_REGISTER on one connection");
        return;
    default: {
        char why[64];
        snprintf(why, sizeof why, "unexpected %s from a worker", msg_type_name(type));
        protocol_error(s, why);
        return;
    }
    }
    /* reached only via `break`: the payload did not decode */
    char why[64];
    snprintf(why, sizeof why, "bad %s payload", msg_type_name(type));
    protocol_error(s, why);
}

static void dispatch(slot_t *s, uint16_t type, const uint8_t *p, uint32_t len)
{
    switch (s->role) {
    case ROLE_UNKNOWN:
        /* The first frame tells us who the peer is. */
        if (type == MSG_W_REGISTER) {
            worker_register(s, p, len);
        } else if (type >= MSG_C_HELLO && type <= MSG_C_CANCEL_CRON) {
            /* Any client request makes this a client connection. Usually it is
             * C_HELLO; anything else gets "log in first" from clients.c (A3)
             * instead of a dropped connection. */
            s->role = ROLE_CLIENT;
            clients_on_frame(s->id, type, p, len);
        } else {
            char why[64];
            snprintf(why, sizeof why, "unexpected first frame %s", msg_type_name(type));
            protocol_error(s, why);
        }
        break;
    case ROLE_WORKER:
        dispatch_worker(s, type, p, len);
        break;
    case ROLE_CLIENT:
        clients_on_frame(s->id, type, p, len);
        break;
    }
}

/* ------------------------------------------------------------ I/O events */

static void handle_readable(slot_t *s)
{
    int id = s->id;
    ssize_t n = conn_fill(&s->c);       /* reads until EAGAIN: never blocks */
    if (n == 0) {
        close_slot(s, true, "peer closed the connection");
        return;
    }
    if (n == -1) {
        char why[96];
        snprintf(why, sizeof why, "read error: %s", strerror(errno));
        close_slot(s, true, why);
        return;
    }
    /* TCP is a byte stream: this read may have delivered half a frame or several.
     * conn_frame() hands out only complete frames; a partial one waits in rx. */
    for (;;) {
        uint16_t type;
        const uint8_t *payload;
        uint32_t len;
        int r = conn_frame(&s->c, &type, &payload, &len);
        if (r == 0)
            break;                      /* need more bytes */
        if (r < 0) {
            protocol_error(s, "bad frame header");
            return;
        }
        dispatch(s, type, payload, len);
        deps_drain();                   /* dependents of jobs this frame finished (A7) */
        if (!slot_alive(s, id))
            return;                     /* the frame (or a callback) closed it */
    }
}

static void handle_writable(slot_t *s)
{
    if (conn_flush(&s->c) < 0) {        /* EPIPE/ECONNRESET: SIGPIPE is ignored */
        char why[96];
        snprintf(why, sizeof why, "write error: %s", strerror(errno));
        close_slot(s, true, why);
    }
}

static void format_peer(const struct sockaddr_storage *ss, char out[64])
{
    if (sockaddr_to_str(ss, out, 64) < 0)
        strlcpy_osn(out, "?", 64);
}

static void accept_all(void)
{
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int fd = accept(g_listen_fd, (struct sockaddr *)&ss, &sl);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;                 /* no more pending connections */
            if ((errno == EMFILE || errno == ENFILE) && g_spare_fd >= 0) {
                /* Out of fds. If we just returned, the pending connection would
                 * keep the listen fd readable and poll() would spin. Free our
                 * spare fd, accept and immediately close the connection, then
                 * re-reserve the spare. */
                close(g_spare_fd);
                int x = accept(g_listen_fd, NULL, NULL);
                if (x >= 0)
                    close(x);
                g_spare_fd = open("/dev/null", O_RDONLY);
                log_line("Out of file descriptors; refused a connection");
                continue;
            }
            log_line("accept: %s", strerror(errno));
            return;
        }

        char peer[64];
        format_peer(&ss, peer);

        int idx = -1;
        for (int i = 0; i < SERVER_MAX_CONNS; i++)
            if (!g_slots[i].used) { idx = i; break; }
        if (idx < 0) {
            close(fd);
            log_line("Connection table full (%d); refused %s", SERVER_MAX_CONNS, peer);
            continue;
        }
        /* Non-blocking: read()/write() return EAGAIN instead of stalling the loop.
         * (Linux does not inherit O_NONBLOCK from the listening socket.)
         * Close-on-exec: never leak sockets into a child process. */
        if (set_nonblock(fd) < 0 || set_cloexec(fd) < 0) {
            log_line("fcntl on new connection from %s: %s", peer, strerror(errno));
            close(fd);
            continue;
        }
        slot_t *s = &g_slots[idx];
        memset(s, 0, sizeof *s);
        s->used = true;
        s->id = g_next_conn_id++;
        s->role = ROLE_UNKNOWN;
        s->wid = -1;
        strlcpy_osn(s->peer, peer, sizeof s->peer);
        conn_init(&s->c, fd);
    }
}

/* ------------------------------------------------------------- signals */

static void on_signal(int sig)
{
    /* Only async-signal-safe work here: one write() into the self-pipe.
     * The loop sees the pipe readable and handles the signal normally. */
    self_pipe_notify(g_sig_pipe[1], (uint8_t)sig);
}

static int install_signals(void)
{
    if (self_pipe_init(g_sig_pipe) < 0)
        return -1;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;           /* poll() still returns EINTR; other calls resume */
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0)
        return -1;
    return 0;
}

/* Returns true if a shutdown signal arrived. */
static bool drain_signal_pipe(void)
{
    bool stop = false;
    uint8_t buf[64];
    for (;;) {
        ssize_t n = read(g_sig_pipe[0], buf, sizeof buf);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++)
                if (buf[i] == SIGINT || buf[i] == SIGTERM)
                    stop = true;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;                          /* EAGAIN: pipe empty */
    }
    return stop;
}

/* ------------------------------------------------------------- the loop */

static void server_on_tick(int64_t now)
{
    sched_tick(now);                    /* heartbeat timeouts + scheduling pass (Track B) */
    deps_drain();                       /* e.g. a job that failed after a worker died */
    cron_tick(now);                     /* -every templates whose time has come (A7) */
}

/* Raise the soft fd limit a little so the 1024-entry table can actually be
 * filled (the common default soft limit is exactly 1024). Failure is harmless. */
static void raise_fd_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
        return;
    rlim_t want = 2048;
    if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < want)
        want = rl.rlim_max;
    if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < want) {
        rl.rlim_cur = want;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
}

static void shutdown_all(void)
{
    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        slot_t *s = &g_slots[i];
        if (!s->used)
            continue;
        if (!s->dead)
            conn_flush(&s->c);          /* best effort: whatever the kernel takes now */
        conn_close(&s->c);
        memset(s, 0, sizeof *s);
    }
    close(g_listen_fd);
    close(g_udp_fd);
    close(g_sig_pipe[0]);
    close(g_sig_pipe[1]);
    if (g_spare_fd >= 0)
        close(g_spare_fd);
}

/* pollfd array: [0] listen, [1] UDP, [2] self-pipe, then one per connection. */
#define FIXED_FDS 3
static struct pollfd g_pfd[FIXED_FDS + SERVER_MAX_CONNS];
static int           g_pfd_slot[FIXED_FDS + SERVER_MAX_CONNS];
static int           g_pfd_id[FIXED_FDS + SERVER_MAX_CONNS];

int server_run(uint16_t tcp_port, uint16_t disc_port)
{
    g_tcp_port = tcp_port;
    raise_fd_limit();

    g_listen_fd = tcp_listen(tcp_port, 128);
    if (g_listen_fd < 0) {
        log_line("Error: cannot listen on TCP port %u: %s", (unsigned)tcp_port, strerror(errno));
        return 1;
    }
    /* Non-blocking listener: accept() returns EAGAIN when the backlog is empty,
     * so accept_all() can take every pending connection and then return. */
    if (set_nonblock(g_listen_fd) < 0 || set_cloexec(g_listen_fd) < 0) {
        log_line("Error: fcntl on listen socket: %s", strerror(errno));
        return 1;
    }
    g_udp_fd = discovery_responder_open(disc_port);
    if (g_udp_fd < 0) {
        log_line("Error: cannot open the discovery responder on UDP port %u "
                 "(is another scheduler using it? try -discovery-port)", (unsigned)disc_port);
        return 1;
    }
    if (install_signals() < 0) {
        log_line("Error: cannot install signal handlers: %s", strerror(errno));
        return 1;
    }
    g_spare_fd = open("/dev/null", O_RDONLY);

    log_line("Started on port %u. Algorithm: %s", (unsigned)tcp_port, algo_name(sched_algo()));
    log_line("Discovery responder listening on UDP port %u.", (unsigned)disc_port);
    log_line("Listening for incoming connections...");

    int64_t next_tick = now_ms() + TICK_MS;

    for (;;) {
        /* 1. Build the pollfd array for this iteration. */
        int n = 0;
        g_pfd[n++] = (struct pollfd){ .fd = g_listen_fd, .events = POLLIN };
        g_pfd[n++] = (struct pollfd){ .fd = g_udp_fd, .events = POLLIN };
        g_pfd[n++] = (struct pollfd){ .fd = g_sig_pipe[0], .events = POLLIN };
        for (int i = 0; i < SERVER_MAX_CONNS; i++) {
            slot_t *s = &g_slots[i];
            if (!s->used || s->dead)
                continue;
            short ev = POLLIN;
            /* Ask for POLLOUT only while output is queued: an idle socket is
             * almost always writable, so asking every time would make poll()
             * return immediately forever (a busy loop). */
            if (conn_pending(&s->c) > 0 ||
                (s->role == ROLE_WORKER && s->wid >= 0 && xfer_pending(s->wid)))
                ev |= POLLOUT;          /* ... or while a binary still has to stream out */
            g_pfd[n] = (struct pollfd){ .fd = s->c.fd, .events = ev };
            g_pfd_slot[n] = i;
            g_pfd_id[n] = s->id;
            n++;
        }

        /* 2. Sleep until something is ready or the next tick is due. Never sleep(). */
        int64_t now = now_ms();
        int timeout = next_tick > now ? (int)(next_tick - now) : 0;
        int r = poll(g_pfd, (nfds_t)n, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;               /* a signal arrived; the self-pipe has it */
            log_line("poll: %s", strerror(errno));
            shutdown_all();
            return 1;
        }

        /* 3. Signals first: SIGINT/SIGTERM end the loop cleanly. */
        if (g_pfd[2].revents & POLLIN) {
            if (drain_signal_pipe()) {
                log_line("Shutting down.");
                shutdown_all();
                return 0;
            }
        }

        /* 4. New connections and discovery datagrams. */
        if (g_pfd[0].revents & POLLIN)
            accept_all();
        if (g_pfd[1].revents & POLLIN)
            discovery_responder_handle(g_udp_fd, g_tcp_port);

        /* 5. Connections. POLLHUP/POLLERR are handled as "readable": read()
         * then returns 0 or an error, after delivering any bytes still queued. */
        for (int k = FIXED_FDS; k < n; k++) {
            short re = g_pfd[k].revents;
            if (!re)
                continue;
            slot_t *s = &g_slots[g_pfd_slot[k]];
            int id = g_pfd_id[k];
            if (!slot_alive(s, id))
                continue;               /* closed earlier in this iteration */
            if (re & POLLNVAL) {
                close_slot(s, true, "invalid fd");
                continue;
            }
            if (re & (POLLIN | POLLHUP | POLLERR))
                handle_readable(s);
            if ((re & POLLOUT) && slot_alive(s, id))
                handle_writable(s);
        }

        /* 6. Timer: tick every TICK_MS. If we fell more than 1 s behind
         * (e.g. the laptop was suspended), resync instead of firing a burst. */
        now = now_ms();
        if (now >= next_tick) {
            server_on_tick(now);
            next_tick += TICK_MS;
            if (now - next_tick > 1000)
                next_tick = now + TICK_MS;
        }

        /* 7. Move queued transfer items into workers' output buffers (bounded by
         * the low-water mark), then push out what this iteration queued (replies,
         * events, chunks) without waiting for another poll() round. */
        xfer_pump_all();
        for (int i = 0; i < SERVER_MAX_CONNS; i++) {
            slot_t *s = &g_slots[i];
            if (!s->used || s->dead)
                continue;
            if (conn_pending(&s->c) > 0)
                handle_writable(s);
            if (slot_alive(s, s->id) && s->closing && conn_pending(&s->c) == 0)
                close_slot(s, true, "after W_BYE");
        }

        /* 8. Free connections closed during this iteration. */
        reap_dead();
    }
}

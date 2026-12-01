/*
 * repl.c — the interactive client (Track A, A4).
 *
 * TWO INPUTS, ONE THREAD
 * The client must print "[Event] ..." lines while the user sits at "client> ".
 * So one thread poll()s three fds together: stdin, the scheduler socket, and a
 * self-pipe that carries SIGINT. Whatever is ready gets handled; nothing blocks.
 *
 * WHY STDIN STAYS BLOCKING
 * O_NONBLOCK is a property of the open file description, and the terminal's
 * description is SHARED with the parent shell. Setting it on our stdin would
 * leave the shell with a non-blocking terminal after we exit (its reads would
 * fail with EAGAIN). We never set it: poll() already tells us when read(0)
 * will not block. Only the socket, which is ours alone, is non-blocking.
 *
 * TERMINAL CANONICAL MODE
 * The kernel's line discipline buffers what the user types until Enter, so
 * read(0) returns whole lines. Half-typed text stays in the kernel's buffer
 * while we print an event: it is not lost, the screen just looks interleaved.
 * Ctrl+C makes the line discipline discard that buffer and send SIGINT;
 * Ctrl+D on an empty line makes read() return 0 (EOF). Ctrl+D is not a signal.
 *
 * STATES
 *   ASK_NAME    "Username: " shown, waiting for a typed name
 *   HELLO_WAIT  C_HELLO sent, waiting for S_HELLO_ACK
 *   IDLE        "client> " shown; typed lines run one at a time
 *   WAITING     a request was sent; waiting for the S_REPLY with that req_type
 *   LOGS        receiving S_LOG_DATA until S_LOG_END
 *   FOLLOW      `logs -f`: output printed as it arrives, until the job ends
 *               (footer) or the user presses Ctrl+C
 *   FOLLOW_STOP Ctrl+C sent C_LOGS_STOP; waiting (max 3 s) for S_LOG_END
 * Lines typed while not IDLE are queued and run afterwards.
 */
#include "repl.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cmdparse.h"
#include "discovery.h"
#include "msg.h"
#include "net.h"
#include "protocol.h"
#include "util.h"
#include "wire.h"

#define REQUEST_TIMEOUT_MS   10000   /* no S_REPLY within 10 s -> give up on it */
#define CONNECT_TIMEOUT_MS   3000
#define RECONNECT_PAUSE_MS   2000    /* between reconnect rounds */
#define INBUF_BYTES          8192    /* longest line we accept from stdin */
#define LINEQ_CAP            1024    /* typed-ahead lines waiting to run */
#define STOP_TIMEOUT_MS      3000    /* after Ctrl+C in follow mode */

typedef enum { ST_ASK_NAME, ST_HELLO_WAIT, ST_IDLE, ST_WAITING, ST_LOGS,
               ST_FOLLOW, ST_FOLLOW_STOP } state_t;

/* returned by functions that may decide the client should exit */
enum { GO_ON = 0, GO_EXIT = 1 };

static const client_cfg_t *g_cfg;

static conn_t   g_conn;
static bool     g_connected;
static int      g_sig[2] = { -1, -1 };

static state_t  g_state;
static uint16_t g_req_type;          /* WAITING/LOGS: the MSG_C_* in flight */
static int64_t  g_deadline;          /* WAITING/LOGS/HELLO_WAIT/FOLLOW_STOP: give-up time */
static uint32_t g_logs_job;          /* job of the logs request in flight */
static bool     g_logs_follow;       /* ... and whether it was `logs -f` */

static char     g_user[USERNAME_MAX];
static bool     g_have_user;         /* logged in at least once: re-login automatically */
static bool     g_relogin;           /* the HELLO in flight is an automatic re-login */

/* stdin */
static bool     g_tty;               /* stdin is a terminal (it echoes what is typed) */
static bool     g_stdin_eof;
static char     g_in[INBUF_BYTES];
static size_t   g_in_len;
static char    *g_lineq[LINEQ_CAP];
static int      g_lq_head, g_lq_len;

/* output: remember whether the cursor is at the start of a line */
static bool     g_line_start = true;

/* ------------------------------------------------------------------ output */

static void out_bytes(const char *p, size_t n)
{
    if (n == 0)
        return;
    fwrite(p, 1, n, stdout);
    fflush(stdout);
    g_line_start = p[n - 1] == '\n';
}

static void out_str(const char *s) { out_bytes(s, strlen(s)); }

static void out_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out_printf(const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    out_bytes(buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
}

static void ensure_line_start(void)
{
    if (!g_line_start)
        out_str("\n");
}

static void show_prompt(void)
{
    ensure_line_start();
    out_str(g_state == ST_ASK_NAME ? "Username: " : "client> ");
}

/* ---------------------------------------------------------------- username */

bool username_ok(const char *u)
{
    size_t n = strlen(u);
    if (n < 1 || n > USERNAME_MAX - 1)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = u[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-' || c == '.';
        if (!ok)
            return false;
    }
    return true;
}

/* -------------------------------------------------------------- line queue */

static void lineq_push(const char *s, size_t n)
{
    if (g_lq_len == LINEQ_CAP)
        return;                          /* cannot happen: stdin is not polled when full */
    char *copy = xmalloc(n + 1);
    memcpy(copy, s, n);
    copy[n] = '\0';
    if (n > 0 && copy[n - 1] == '\r')
        copy[n - 1] = '\0';
    g_lineq[(g_lq_head + g_lq_len) % LINEQ_CAP] = copy;
    g_lq_len++;
}

static char *lineq_pop(void)
{
    if (g_lq_len == 0)
        return NULL;
    char *s = g_lineq[g_lq_head];
    g_lq_head = (g_lq_head + 1) % LINEQ_CAP;
    g_lq_len--;
    return s;
}

static bool lineq_has_exit(void)
{
    for (int i = 0; i < g_lq_len; i++) {
        cmd_t c;
        char err[256];
        if (parse_command(g_lineq[(g_lq_head + i) % LINEQ_CAP], &c, err, sizeof err) == 0 &&
            c.kind == CMD_EXIT)
            return true;
    }
    return false;
}

/* read() whatever stdin has (poll() said it will not block) and queue whole lines */
static void read_stdin(void)
{
    ssize_t n = read(STDIN_FILENO, g_in + g_in_len, sizeof g_in - g_in_len);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN)
            return;
        n = 0;                           /* a real error: treat it like end of input */
    }
    if (n == 0) {
        /* EOF: Ctrl+D on an empty line, or the end of piped input. A last line
         * without '\n' still counts. */
        g_stdin_eof = true;
        if (g_in_len > 0)
            lineq_push(g_in, g_in_len);
        g_in_len = 0;
        return;
    }
    g_in_len += (size_t)n;
    size_t start = 0;
    for (size_t i = 0; i < g_in_len; i++) {
        if (g_in[i] == '\n') {
            lineq_push(g_in + start, i - start);
            start = i + 1;
        }
    }
    memmove(g_in, g_in + start, g_in_len - start);
    g_in_len -= start;
    if (g_in_len == sizeof g_in) {       /* absurdly long line: take it as is */
        lineq_push(g_in, g_in_len);
        g_in_len = 0;
    }
}

/* ----------------------------------------------------------------- signals */

static void on_sigint(int sig)
{
    /* async-signal-safe: one write() into the self-pipe; the loop does the rest */
    self_pipe_notify(g_sig[1], (uint8_t)sig);
}

static int install_sigint(void)
{
    if (self_pipe_init(g_sig) < 0)
        return -1;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    return sigaction(SIGINT, &sa, NULL);
}

/* Returns true if at least one SIGINT was pending. */
static bool drain_sig_pipe(void)
{
    bool got = false;
    uint8_t b[64];
    ssize_t n;
    while ((n = read(g_sig[0], b, sizeof b)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0)
            got = true;
    return got;
}

/* ------------------------------------------------------------- connection */

static int64_t now(void) { return now_ms(); }

/* Discovery first (spec §2C/§3), then the fallback address. Prints the spec's
 * lines only when `loud` (initial connect); reconnect rounds stay quiet. */
static int find_and_connect(bool loud)
{
    char ip[64];
    uint16_t port = 0;
    bool found = discovery_find(g_cfg->disc_port, "client", ip, &port) == 0;
    int fd = -1;
    if (found) {
        fd = tcp_connect(ip, port, CONNECT_TIMEOUT_MS);
        if (fd < 0 && loud)
            out_printf("[Client] Could not connect to %s:%u: %s.\n", ip, (unsigned)port, strerror(errno));
    }
    if (fd < 0 && g_cfg->have_fallback) {
        if (!found && loud)
            out_printf("[Client] No discovery reply, using fallback %s:%u.\n",
                       g_cfg->fallback_ip, (unsigned)g_cfg->fallback_port);
        fd = tcp_connect(g_cfg->fallback_ip, g_cfg->fallback_port, CONNECT_TIMEOUT_MS);
        if (fd < 0 && loud)
            out_printf("[Client] Error: cannot connect to %s:%u: %s.\n", g_cfg->fallback_ip,
                       (unsigned)g_cfg->fallback_port, strerror(errno));
    }
    if (fd < 0 && loud && !found && !g_cfg->have_fallback)
        out_str("[Client] Error: no scheduler found via discovery and no fallback address given.\n");
    return fd;
}

static void attach_socket(int fd)
{
    /* Non-blocking applies to the SOCKET only (never stdin, see the top of
     * this file): conn_fill() then reads until EAGAIN and stops. */
    set_nonblock(fd);
    conn_init(&g_conn, fd);
    g_connected = true;
}

static int send_msg(uint16_t type, const void *m)
{
    if (msg_queue(&g_conn, type, m) < 0)
        return -1;
    return conn_flush(&g_conn);      /* whatever does not fit now goes out on POLLOUT */
}

static void send_hello(const char *name)
{
    m_hello_t h;
    memset(&h, 0, sizeof h);
    strlcpy_osn(h.username, name, sizeof h.username);
    strlcpy_osn(g_user, name, sizeof g_user);
    send_msg(MSG_C_HELLO, &h);       /* a send error shows up as EOF on the next read */
    g_state = ST_HELLO_WAIT;
    g_deadline = now() + REQUEST_TIMEOUT_MS;
}

/* Wait up to ms for stdin/SIGINT only (used between reconnect rounds).
 * GO_EXIT if the user typed exit/quit or closed stdin. */
static int idle_wait(int ms)
{
    int64_t end = now() + ms;
    for (;;) {
        if (g_stdin_eof || lineq_has_exit())
            return GO_EXIT;
        int64_t left = end - now();
        if (left <= 0)
            return GO_ON;
        struct pollfd p[2] = { { .fd = g_sig[0], .events = POLLIN },
                               { .fd = STDIN_FILENO, .events = POLLIN } };
        int np = g_lq_len < LINEQ_CAP ? 2 : 1;
        int r = poll(p, (nfds_t)np, (int)left);
        if (r < 0 && errno != EINTR)
            return GO_ON;
        if (r > 0 && (p[0].revents & POLLIN))
            drain_sig_pipe();        /* Ctrl+C while reconnecting: ignored */
        if (r > 0 && np == 2 && (p[1].revents & (POLLIN | POLLHUP | POLLERR)))
            read_stdin();
    }
}

/* Spec §2C/§3: on EOF/error, rediscover, reconnect, and re-send the username
 * automatically. Returns GO_EXIT if the user quits while we are trying. */
static int connection_lost(void)
{
    ensure_line_start();
    out_str("[Client] Connection lost. Reconnecting...\n");
    if (g_state == ST_WAITING || g_state == ST_LOGS || g_state == ST_FOLLOW ||
        g_state == ST_FOLLOW_STOP)
        out_str("[Client] Command interrupted by disconnect.\n");
    conn_close(&g_conn);
    g_connected = false;

    for (;;) {
        if (g_stdin_eof || lineq_has_exit())
            return GO_EXIT;
        int fd = find_and_connect(false);          /* discovery: up to 3 x 2 s */
        if (fd >= 0) {
            attach_socket(fd);
            break;
        }
        if (idle_wait(RECONNECT_PAUSE_MS) == GO_EXIT)
            return GO_EXIT;
    }

    if (g_have_user) {
        g_relogin = true;
        send_hello(g_user);                        /* no prompt: same name as before */
    } else {
        g_state = ST_ASK_NAME;
        show_prompt();
    }
    return GO_ON;
}

/* ----------------------------------------------------------------- frames */

static void enter_idle(void)
{
    g_state = ST_IDLE;
    show_prompt();
}

static void on_frame(uint16_t type, const uint8_t *p, uint32_t len)
{
    switch (type) {
    case MSG_S_EVENT: {
        static m_event_t ev;
        if (msg_decode(type, p, len, &ev) < 0)
            return;
        /* "\n[Event] ..." when the cursor sits after a prompt, then the prompt again */
        ensure_line_start();
        out_printf("[Event] %s\n", ev.text);
        if (g_state == ST_IDLE || g_state == ST_ASK_NAME)
            show_prompt();
        return;
    }
    case MSG_S_HELLO_ACK: {
        m_hello_ack_t a;
        if (g_state != ST_HELLO_WAIT || msg_decode(type, p, len, &a) < 0)
            return;
        if (a.ok) {
            if (g_relogin)
                out_printf("[Client] Reconnected as %s.\n", g_user);
            else
                out_printf("%s\n", a.message);     /* "Logged in as lordz." */
            g_have_user = true;
            g_relogin = false;
            enter_idle();
        } else {
            out_printf("%s\n", a.message);
            g_relogin = false;
            g_state = ST_ASK_NAME;
            show_prompt();
        }
        return;
    }
    case MSG_S_REPLY: {
        m_reply_t r;
        if (msg_decode(type, p, len, &r) < 0)
            return;
        if (g_state != ST_WAITING || r.req_type != g_req_type)
            return;                                /* late reply to a timed-out request */
        /* The scheduler composed complete lines: print them verbatim. */
        out_bytes((const char *)r.text, r.text_len);
        if (r.text_len > 0 && r.text[r.text_len - 1] != '\n')
            out_str("\n");
        if (r.req_type == MSG_C_LOGS && r.status == REPLY_OK) {
            if (g_logs_follow) {
                g_state = ST_FOLLOW;               /* no timeout: a job may run for hours */
            } else {
                g_state = ST_LOGS;
                g_deadline = now() + REQUEST_TIMEOUT_MS;
            }
        } else {
            enter_idle();
        }
        return;
    }
    case MSG_S_LOG_DATA: {
        m_log_data_t d;
        /* In FOLLOW_STOP the user asked to stop: bytes still in flight are dropped. */
        if ((g_state != ST_LOGS && g_state != ST_FOLLOW) || msg_decode(type, p, len, &d) < 0 ||
            d.job_id != g_logs_job)
            return;
        out_bytes((const char *)d.data, d.len);    /* raw job output, written immediately */
        g_deadline = now() + REQUEST_TIMEOUT_MS;
        return;
    }
    case MSG_S_LOG_END: {
        m_log_end_t e;
        if ((g_state != ST_LOGS && g_state != ST_FOLLOW && g_state != ST_FOLLOW_STOP) ||
            msg_decode(type, p, len, &e) < 0 || e.job_id != g_logs_job)
            return;
        if (e.footer[0]) {
            ensure_line_start();
            out_printf("%s\n", e.footer);
        }
        enter_idle();
        return;
    }
    default:
        return;                                    /* nothing else is meant for a client */
    }
}

/* GO_EXIT only if a reconnect ended with the user quitting. */
static int on_socket_readable(void)
{
    ssize_t n = conn_fill(&g_conn);
    if (n == 0 || n == -1)
        return connection_lost();
    for (;;) {
        uint16_t type;
        const uint8_t *payload;
        uint32_t len;
        int r = conn_frame(&g_conn, &type, &payload, &len);
        if (r == 0)
            return GO_ON;
        if (r < 0)
            return connection_lost();              /* garbage on the stream */
        on_frame(type, payload, len);
    }
}

/* ---------------------------------------------------------------- commands */

static int run_command(const char *line)
{
    cmd_t c;
    char err[2048];
    if (parse_command(line, &c, err, sizeof err) < 0) {
        out_printf("%s\n", err);
        show_prompt();
        return GO_ON;
    }
    switch (c.kind) {
    case CMD_NONE:
        show_prompt();
        return GO_ON;
    case CMD_HELP:
        out_str(cmd_help_text());
        show_prompt();
        return GO_ON;
    case CMD_EXIT:
        return GO_EXIT;
    default:
        break;
    }

    uint16_t type = cmd_msg_type(&c);
    m_job_ref_t ref = { .job_id = c.id };
    m_logs_t logs = { .job_id = c.id, .follow = c.follow };
    m_cancel_cron_t cc = { .template_id = c.id };
    const void *m = NULL;
    switch (c.kind) {
    case CMD_STATUS: case CMD_CANCEL: case CMD_MIGRATE: m = &ref; break;
    case CMD_LOGS:        m = &logs; break;
    case CMD_CANCEL_CRON: m = &cc; break;
    case CMD_SUBMIT:      m = &c.submit; break;
    default:              m = NULL; break;        /* nodes, crons: empty payload */
    }
    g_state = ST_WAITING;
    g_req_type = type;
    g_deadline = now() + REQUEST_TIMEOUT_MS;
    g_logs_job = c.id;
    g_logs_follow = c.kind == CMD_LOGS && c.follow;
    if (send_msg(type, m) < 0)
        return connection_lost();
    return GO_ON;
}

static int name_entered(const char *line)
{
    /* trim spaces around the name */
    char name[256];
    while (*line == ' ' || *line == '\t')
        line++;
    strlcpy_osn(name, line, sizeof name);
    size_t n = strlen(name);
    while (n > 0 && (name[n - 1] == ' ' || name[n - 1] == '\t'))
        name[--n] = '\0';
    if (!username_ok(name)) {
        out_str("Invalid username: use 1-31 letters, digits, '_', '-', '.'\n");
        show_prompt();
        return GO_ON;
    }
    send_hello(name);
    return GO_ON;
}

/* Run queued lines while we are ready for input. GO_EXIT when the client should end. */
static int run_queued(void)
{
    while (g_state == ST_IDLE || g_state == ST_ASK_NAME) {
        char *line = lineq_pop();
        if (!line)
            return g_stdin_eof ? GO_EXIT : GO_ON;  /* EOF and nothing left: done */
        if (g_tty)
            g_line_start = true;                   /* the terminal echoed the Enter */
        else
            out_printf("%s\n", line);              /* piped input: show what runs */
        int rc = g_state == ST_IDLE ? run_command(line) : name_entered(line);
        free(line);
        if (rc == GO_EXIT)
            return GO_EXIT;
    }
    return GO_ON;
}

static void on_deadline(void)
{
    if (g_state == ST_WAITING || g_state == ST_LOGS) {
        ensure_line_start();
        out_str("[Client] No reply from scheduler (timeout).\n");
        enter_idle();
    } else if (g_state == ST_FOLLOW_STOP) {
        enter_idle();                              /* no S_LOG_END within 3 s: give up */
    }
}

/* Ctrl+C. At a prompt (decision 15): the terminal already threw the typed line
 * away; show a fresh prompt. In follow mode (spec §3/§6): stop following but
 * keep the client running. While any other request is in flight: ignored. */
static int handle_ctrl_c(void)
{
    if (g_state == ST_IDLE || g_state == ST_ASK_NAME) {
        out_str("\n");
        show_prompt();
    } else if (g_state == ST_FOLLOW) {
        m_job_ref_t stop = { .job_id = g_logs_job };
        out_str("\n");
        g_state = ST_FOLLOW_STOP;
        g_deadline = now() + STOP_TIMEOUT_MS;
        if (send_msg(MSG_C_LOGS_STOP, &stop) < 0)
            return connection_lost();
    }
    return GO_ON;
}

/* ------------------------------------------------------------------- loop */

int repl_run(const client_cfg_t *cfg)
{
    g_cfg = cfg;
    g_tty = isatty(STDIN_FILENO);
    if (install_sigint() < 0) {
        fprintf(stderr, "[Client] Error: cannot install the SIGINT handler: %s\n", strerror(errno));
        return 1;
    }

    int fd = find_and_connect(true);
    if (fd < 0)
        return 1;
    attach_socket(fd);
    out_str("[Client] Connected to Scheduler.\n");

    if (cfg->have_user) {
        send_hello(cfg->user);                     /* -user given and valid: no prompt */
    } else {
        g_state = ST_ASK_NAME;
        show_prompt();
    }

    int rc = 0;
    for (;;) {
        if (run_queued() == GO_EXIT)
            break;

        struct pollfd p[3];
        int n = 0, i_sock = -1, i_in = -1;
        p[n++] = (struct pollfd){ .fd = g_sig[0], .events = POLLIN };
        if (g_connected) {
            i_sock = n;
            p[n++] = (struct pollfd){ .fd = g_conn.fd,
                                      .events = POLLIN | (conn_pending(&g_conn) ? POLLOUT : 0) };
        }
        if (!g_stdin_eof && g_lq_len < LINEQ_CAP) {
            i_in = n;
            p[n++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        }
        int timeout = -1;                          /* idle: sleep until something happens */
        if (g_state == ST_WAITING || g_state == ST_LOGS || g_state == ST_HELLO_WAIT ||
            g_state == ST_FOLLOW_STOP) {
            int64_t left = g_deadline - now();
            timeout = left > 0 ? (int)left : 0;
        }

        int r = poll(p, (nfds_t)n, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            out_printf("[Client] Error: poll: %s\n", strerror(errno));
            rc = 1;
            break;
        }

        if ((p[0].revents & POLLIN) && drain_sig_pipe()) {
            if (handle_ctrl_c() == GO_EXIT)
                break;
        }
        if (i_sock >= 0 && (p[i_sock].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            if (on_socket_readable() == GO_EXIT)
                break;
        } else if (i_sock >= 0 && (p[i_sock].revents & POLLOUT)) {
            if (conn_flush(&g_conn) < 0 && connection_lost() == GO_EXIT)
                break;
        }
        if (i_in >= 0 && (p[i_in].revents & (POLLIN | POLLHUP | POLLERR)))
            read_stdin();

        if ((g_state == ST_WAITING || g_state == ST_LOGS || g_state == ST_FOLLOW_STOP) &&
            now() >= g_deadline) {
            on_deadline();
        } else if (g_state == ST_HELLO_WAIT && now() >= g_deadline) {
            ensure_line_start();
            out_str("[Client] No reply from scheduler (timeout).\n");
            if (connection_lost() == GO_EXIT)
                break;
        }
    }

    ensure_line_start();                           /* leave the shell on a fresh line */
    if (g_connected)
        conn_close(&g_conn);
    char *s;
    while ((s = lineq_pop()) != NULL)
        free(s);
    return rc;
}

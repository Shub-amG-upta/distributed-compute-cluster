/*
 * clients.c — client sessions and command handling on the scheduler (Track A, A3).
 *
 * Request/response over one TCP stream: the client sends one C_* request and
 * gets exactly one S_REPLY tagged with the request's type (req_type).
 * Asynchronous S_EVENTs may arrive in between. Reply text is rendered here,
 * as complete lines, and the client prints it verbatim, so the client stays
 * simple and every user sees identical output.
 *
 * A session is attached to a connection, not to a person: two connections may
 * log in with the same username (decision 9), and events for that user go to
 * every one of them.
 */
#include "clients.h"
#include "cron.h"
#include "deps.h"

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "logbuf.h"
#include "msg.h"
#include "names.h"
#include "protocol.h"
#include "render.h"
#include "sched_api.h"
#include "server.h"
#include "sha256.h"
#include "util.h"

typedef struct {
    bool used;
    int  conn_id;
    bool logged_in;
    char username[USERNAME_MAX];
} session_t;

/* One session per client connection, so the connection table size is enough. */
static session_t g_sess[SERVER_MAX_CONNS];

/* --------------------------------------------------------------- sessions */

static session_t *session_find(int conn_id)
{
    for (int i = 0; i < SERVER_MAX_CONNS; i++)
        if (g_sess[i].used && g_sess[i].conn_id == conn_id)
            return &g_sess[i];
    return NULL;
}

static session_t *session_get(int conn_id)
{
    session_t *s = session_find(conn_id);
    if (s)
        return s;
    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        if (!g_sess[i].used) {
            memset(&g_sess[i], 0, sizeof g_sess[i]);
            g_sess[i].used = true;
            g_sess[i].conn_id = conn_id;
            return &g_sess[i];
        }
    }
    return NULL;   /* cannot happen: at most SERVER_MAX_CONNS connections exist */
}

/* Spec §3: 1..31 characters from [A-Za-z0-9_.-]. */
static bool username_valid(const char *u)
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

/* ---------------------------------------------------------------- replies */

static void reply_len(int conn_id, uint16_t req_type, uint8_t status, uint32_t value,
                      const char *text, size_t len)
{
    m_reply_t r = { .req_type = req_type, .status = status, .value = value,
                    .text = (const uint8_t *)text, .text_len = (uint32_t)len };
    server_send(conn_id, MSG_S_REPLY, &r);
}

static void reply(int conn_id, uint16_t req_type, uint8_t status, uint32_t value, const char *text)
{
    reply_len(conn_id, req_type, status, value, text, strlen(text));
}

/* REPLY_ERR with "[Client] Error: <formatted>\n" */
static void reply_err(int conn_id, uint16_t req_type, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void reply_err(int conn_id, uint16_t req_type, const char *fmt, ...)
{
    char msg[OSN_PATH_MAX + 512];      /* room for a full path plus strerror() */
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    char text[sizeof msg + 32];
    snprintf(text, sizeof text, "[Client] Error: %s\n", msg);
    reply(conn_id, req_type, REPLY_ERR, 0, text);
}

/* Text from Track B (cancel/migrate) must end in '\n' so the client's prompt
 * lands on its own line. */
static void reply_lines(int conn_id, uint16_t req_type, uint8_t status, const char *msg)
{
    size_t n = strlen(msg);
    if (n > 0 && msg[n - 1] == '\n') {
        reply(conn_id, req_type, status, 0, msg);
        return;
    }
    char text[1100];
    snprintf(text, sizeof text, "%s\n", msg);
    reply(conn_id, req_type, status, 0, text);
}

/* ------------------------------------------------------------------ login */

/* A username longer than the m_hello_t buffer makes msg_decode fail. Tell that
 * case (a well-formed but too-long string) apart from real garbage, so the user
 * is simply asked again instead of being disconnected. */
static bool hello_is_overlong_name(const uint8_t *p, uint32_t len)
{
    if (len < 2)
        return false;
    uint32_t n = ((uint32_t)p[0] << 8) | p[1];
    return n + 2 == len && n >= USERNAME_MAX;
}

static void send_hello_ack(int conn_id, int ok, const char *message)
{
    m_hello_ack_t ack;
    memset(&ack, 0, sizeof ack);
    ack.ok = (uint8_t)ok;
    strlcpy_osn(ack.message, message, sizeof ack.message);
    server_send(conn_id, MSG_S_HELLO_ACK, &ack);
}

static void handle_hello(session_t *s, const uint8_t *p, uint32_t len)
{
    static const char *invalid = "Invalid username: use 1-31 letters, digits, '_', '-', '.'";
    m_hello_t h;
    if (msg_decode(MSG_C_HELLO, p, len, &h) < 0) {
        if (hello_is_overlong_name(p, len)) {
            send_hello_ack(s->conn_id, 0, invalid);
            return;
        }
        server_protocol_error(s->conn_id, "bad C_HELLO payload");
        return;
    }
    if (!username_valid(h.username)) {
        send_hello_ack(s->conn_id, 0, invalid);   /* stay logged out; the client asks again */
        return;
    }
    /* Duplicate usernames are allowed (decision 9). A HELLO after login replaces
     * the name: that is what a reconnecting client sends. */
    strlcpy_osn(s->username, h.username, sizeof s->username);
    s->logged_in = true;

    char msg[64];
    snprintf(msg, sizeof msg, "Logged in as %s.", s->username);
    send_hello_ack(s->conn_id, 1, msg);
    log_line("Client '%s' logged in from %s", s->username, server_peer(s->conn_id));
}

/* ----------------------------------------------------------------- submit */

/*
 * Check a C_SUBMIT and turn it into a job_spec_t. Returns 0, or -1 with a
 * message (without the "[Client] Error: " prefix) in err.
 * File binaries are hashed here (A6); -depends-on lists are resolved here (A7).
 * A spec with every_s > 0 is a cron template, registered by the caller.
 */
static int build_spec_from_submit(const m_submit_t *m, job_spec_t *spec, char *err, size_t errlen)
{
    if (m->cores < 1)                 { snprintf(err, errlen, "-cores must be at least 1."); return -1; }
    if (m->ram_mb < 1)                { snprintf(err, errlen, "-ram must be at least 1 MB."); return -1; }
    if (m->time_s < 1)                { snprintf(err, errlen, "-time must be at least 1 second."); return -1; }
    if (m->prio < 1 || m->prio > 3)   { snprintf(err, errlen, "-prio must be 1, 2 or 3."); return -1; }
    if (m->path[0] == '\0')           { snprintf(err, errlen, "missing binary path."); return -1; }
    if (m->every_s > 0 && m->depends[0] != '\0') {
        snprintf(err, errlen, "-every cannot be combined with -depends-on.");
        return -1;
    }

    if (strchr(m->path, '/')) {
        /* A file binary. The client already called realpath(); the check is done
         * HERE because the scheduler is the process that will read the file and
         * send it to a worker (spec §3: "the scheduler process has to be able to
         * read it"). */
        if (m->path[0] != '/') {
            snprintf(err, errlen, "binary path '%s' must be absolute.", m->path);
            return -1;
        }
        struct stat st;
        if (stat(m->path, &st) < 0) {
            snprintf(err, errlen, "cannot read binary '%s': %s.", m->path, strerror(errno));
            return -1;
        }
        if (!S_ISREG(st.st_mode)) {
            snprintf(err, errlen, "cannot read binary '%s': not a regular file.", m->path);
            return -1;
        }
        /* access() checks with the real uid: the user the scheduler runs as. */
        if (access(m->path, R_OK) < 0) {
            snprintf(err, errlen, "cannot read binary '%s': %s.", m->path, strerror(errno));
            return -1;
        }
    }
    /* Content addressing (spec §13): the SHA-256 of the bytes, not the file name,
     * identifies a program. Same bytes -> same hash -> a worker that has it can
     * reuse its cached copy; one changed byte -> a different hash -> a new
     * transfer. Hashing is O(file size) ONCE per submit (not per transfer); it is
     * the only blocking file read inside the event loop, and it is bounded
     * (about 100 ms for 30 MB). transfer.c re-hashes while sending to notice a
     * file that was modified after submit. */
    char hash[HASH_HEX_LEN + 1] = "";
    uint64_t bin_size = 0;
    if (strchr(m->path, '/') && sha256_file(m->path, hash, &bin_size) < 0) {
        snprintf(err, errlen, "cannot read binary '%s': %s.", m->path, strerror(errno));
        return -1;
    }

    memset(spec, 0, sizeof *spec);
    strlcpy_osn(spec->path, m->path, sizeof spec->path);
    spec->cores = m->cores;
    spec->ram_mb = m->ram_mb;
    spec->time_s = m->time_s;
    spec->prio = m->prio;
    spec->gpus = m->gpus;
    spec->preemptible = m->preemptible != 0;
    spec->group = m->group;
    spec->every_s = m->every_s;
    spec->ndeps = 0;
    /* "1,2,g3" -> job ids. Groups are expanded NOW (spec §8: resolved at submit). */
    if (m->depends[0] != '\0' && deps_resolve(m->depends, spec, err, errlen) < 0)
        return -1;
    strlcpy_osn(spec->hash, hash, sizeof spec->hash);   /* "" for bare commands */
    spec->bin_size = bin_size;
    /* cron_id / cron_run stay 0: not a cron copy */
    return 0;
}

static void handle_submit(session_t *s, const m_submit_t *m)
{
    char err[OSN_PATH_MAX + 256];      /* messages quote the path */
    job_spec_t spec;
    if (build_spec_from_submit(m, &spec, err, sizeof err) < 0) {
        reply_err(s->conn_id, MSG_C_SUBMIT, "%s", err);
        return;
    }
    uint32_t id = 0;
    char text[1024];
    if (spec.every_s > 0) {
        /* A cron template (spec §12): reply first, then inject the first copy,
         * so the client sees the template id before the "injected" event. */
        if (cron_register(&spec, s->username, &id, err, sizeof err) < 0) {
            reply_err(s->conn_id, MSG_C_SUBMIT, "%s", err);
            return;
        }
        snprintf(text, sizeof text,
                 "[Client] Cron template registered. Template ID: %u (every %us; first run now).\n",
                 id, spec.every_s);
        reply(s->conn_id, MSG_C_SUBMIT, REPLY_OK, id, text);
        cron_inject_now(id);
        return;
    }

    err[0] = '\0';
    submit_status_t rc = sched_submit(&spec, s->username, &id, err, sizeof err);
    switch (rc) {
    case SUBMIT_OK:
        if (spec.ndeps > 0) {
            /* "(WAITING on Job 1)" or "(WAITING on Jobs 1, 4, 5)" */
            sb_t sb;
            sb_init(&sb);
            sb_printf(&sb, "[Client] Job submitted (WAITING on Job%s ", spec.ndeps > 1 ? "s" : "");
            for (int i = 0; i < spec.ndeps; i++)
                sb_printf(&sb, "%s%u", i ? ", " : "", spec.deps[i]);
            sb_printf(&sb, ").\n[Client] Job ID assigned: %u\n", id);
            char *t = sb_take(&sb);
            reply(s->conn_id, MSG_C_SUBMIT, REPLY_OK, id, t);
            free(t);
        } else {
            snprintf(text, sizeof text, "[Client] Job submitted.\n[Client] Job ID assigned: %u\n", id);
            reply(s->conn_id, MSG_C_SUBMIT, REPLY_OK, id, text);
        }
        deps_note_job(sched_job(id));     /* group membership + reverse dependency edges */
        deps_after_submit(id);            /* a dependency may already be finished */
        deps_drain();
        break;
    case SUBMIT_QUEUE_FULL:
        /* Spec §4A: never block the client; refuse clearly instead. */
        snprintf(text, sizeof text, "[Client] Queue is full (%d jobs); job not submitted.\n",
                 QUEUE_CAPACITY);
        reply(s->conn_id, MSG_C_SUBMIT, REPLY_QUEUE_FULL, 0, text);
        break;
    case SUBMIT_INVALID:
    default:
        reply_err(s->conn_id, MSG_C_SUBMIT, "%s", err[0] ? err : "job rejected.");
        break;
    }
}

/* ------------------------------------------------------------ other commands */

static void handle_nodes(session_t *s)
{
    char *t = render_nodes();
    reply(s->conn_id, MSG_C_NODES, REPLY_OK, 0, t);
    free(t);
}

static void handle_status(session_t *s, uint32_t job_id)
{
    const job_t *j = sched_job(job_id);
    if (!j) {
        reply_err(s->conn_id, MSG_C_STATUS, "no such job %u.", job_id);
        return;
    }
    char *t = render_status(j);
    reply(s->conn_id, MSG_C_STATUS, REPLY_OK, job_id, t);
    free(t);
}

static void handle_cancel_or_migrate(session_t *s, uint16_t type, uint32_t job_id)
{
    char msg[512] = "";
    int rc = type == MSG_C_CANCEL ? sched_cancel(job_id, s->username, msg, sizeof msg)
                                  : sched_migrate(job_id, s->username, msg, sizeof msg);
    if (msg[0] == '\0')
        snprintf(msg, sizeof msg, rc == 0 ? "[Client] Done.\n" : "[Client] Error: request refused.\n");
    reply_lines(s->conn_id, type, rc == 0 ? REPLY_OK : REPLY_ERR, msg);
}

static void send_log_data(int conn_id, uint32_t job_id, const uint8_t *p, size_t n)
{
    if (n == 0)
        return;
    m_log_data_t d = { .job_id = job_id, .data = p, .len = (uint32_t)n };
    server_send(conn_id, MSG_S_LOG_DATA, &d);
}

/*
 * C_LOGS: REPLY_OK, then the ring as S_LOG_DATA (oldest first), then:
 *   follow=0                 S_LOG_END now (footer "(no output yet)" if empty)
 *   follow=1, job finished   S_LOG_END "-- Job N finished --" now
 *   follow=1, job not done   subscribe: new output is forwarded as it arrives
 *                            (logbuf.c), and the footer comes when the job ends.
 * All of this happens in one step of the single-threaded loop, so no output
 * can slip in between the ring dump and the subscription.
 */
static void handle_logs(session_t *s, const m_logs_t *m)
{
    const job_t *j = sched_job(m->job_id);
    if (!j) {
        reply_err(s->conn_id, MSG_C_LOGS, "no such job %u.", m->job_id);
        return;
    }
    reply(s->conn_id, MSG_C_LOGS, REPLY_OK, m->job_id, "");

    const uint8_t *p1, *p2;
    size_t n1, n2;
    logbuf_segments(m->job_id, &p1, &n1, &p2, &n2);
    send_log_data(s->conn_id, m->job_id, p1, n1);   /* each ring segment is one frame */
    send_log_data(s->conn_id, m->job_id, p2, n2);

    m_log_end_t end;
    memset(&end, 0, sizeof end);
    end.job_id = m->job_id;
    if (m->follow) {
        if (!job_state_is_terminal(j->state)) {
            logbuf_subscribe(s->conn_id, m->job_id);
            log_line("Client '%s' following Job %u logs", s->username, m->job_id);
            return;                                  /* the footer comes later */
        }
        snprintf(end.footer, sizeof end.footer, "-- Job %u finished --", m->job_id);
    } else if (n1 + n2 == 0) {
        strlcpy_osn(end.footer, "(no output yet)", sizeof end.footer);
    }
    server_send(s->conn_id, MSG_S_LOG_END, &end);
}

/* ----------------------------------------------------------------- dispatch */

static bool is_client_request(uint16_t type)
{
    return type >= MSG_C_HELLO && type <= MSG_C_CANCEL_CRON;
}

void clients_on_frame(int conn_id, uint16_t type, const uint8_t *p, uint32_t len)
{
    if (!is_client_request(type)) {
        char why[64];
        snprintf(why, sizeof why, "unexpected %s from a client", msg_type_name(type));
        server_protocol_error(conn_id, why);
        return;
    }
    session_t *s = session_get(conn_id);
    if (!s) {
        server_close(conn_id);
        return;
    }
    if (type == MSG_C_HELLO) {
        handle_hello(s, p, len);
        return;
    }
    if (!s->logged_in) {
        reply(conn_id, type, REPLY_ERR, 0, "[Client] Error: log in first.\n");
        return;
    }

    /* Decoded structs: m_submit_t is ~1.6 KB, fine on the stack. */
    union {
        m_job_ref_t     ref;
        m_submit_t      submit;
        m_logs_t        logs;
        m_cancel_cron_t cron;
    } m;
    void *out = NULL;
    switch (type) {
    case MSG_C_STATUS: case MSG_C_CANCEL: case MSG_C_MIGRATE: case MSG_C_LOGS_STOP:
        out = &m.ref; break;
    case MSG_C_SUBMIT:      out = &m.submit; break;
    case MSG_C_LOGS:        out = &m.logs; break;
    case MSG_C_CANCEL_CRON: out = &m.cron; break;
    default:                out = NULL; break;   /* C_NODES, C_CRONS: empty payload */
    }
    if (msg_decode(type, p, len, out) < 0) {
        char why[64];
        snprintf(why, sizeof why, "bad %s payload", msg_type_name(type));
        server_protocol_error(conn_id, why);
        return;
    }

    switch (type) {
    case MSG_C_NODES:       handle_nodes(s); break;
    case MSG_C_STATUS:      handle_status(s, m.ref.job_id); break;
    case MSG_C_SUBMIT:      handle_submit(s, &m.submit); break;
    case MSG_C_CANCEL:
    case MSG_C_MIGRATE:     handle_cancel_or_migrate(s, type, m.ref.job_id); break;
    case MSG_C_LOGS:        handle_logs(s, &m.logs); break;
    case MSG_C_LOGS_STOP:              /* Ctrl+C in the client: S_LOG_END with an empty footer */
        logbuf_unsubscribe(conn_id, m.ref.job_id, "");
        break;
    case MSG_C_CRONS: {
        char *t = render_crons();
        reply(conn_id, type, REPLY_OK, 0, t);
        free(t);
        break;
    }
    case MSG_C_CANCEL_CRON: {
        char msg[256];
        int rc = cron_cancel(m.cron.template_id, msg, sizeof msg);
        reply(conn_id, type, rc == 0 ? REPLY_OK : REPLY_ERR, m.cron.template_id, msg);
        break;
    }
    }
}

void clients_on_close(int conn_id)
{
    session_t *s = session_find(conn_id);
    if (!s)
        return;
    if (s->logged_in)
        log_line("Client '%s' disconnected.", s->username);
    logbuf_drop_conn(conn_id);         /* its follows end silently: nobody to tell */
    memset(s, 0, sizeof *s);
}

/* Part 2 of sched_api.h: "[Event] <text>" to EVERY session logged in as user. */
void out_event(const char *user, const char *fmt, ...)
{
    if (!user)
        return;
    m_event_t ev;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.text, sizeof ev.text, fmt, ap);   /* format once, send to all */
    va_end(ap);

    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        session_t *s = &g_sess[i];
        if (s->used && s->logged_in && strcmp(s->username, user) == 0)
            server_send(s->conn_id, MSG_S_EVENT, &ev);
    }
}

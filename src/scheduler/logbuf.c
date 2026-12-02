/*
 * logbuf.c — job output on the scheduler (Track A, A2 + A5).
 *
 * 1. One fixed-size RING BUFFER of output per job (spec §6: last 64 KB).
 *    A ring is an array of LOGBUF_BYTES bytes plus two numbers:
 *      start = index of the oldest stored byte
 *      len   = how many bytes are stored (0..LOGBUF_BYTES)
 *    The next byte is written at (start + len) % LOGBUF_BYTES. When the ring is
 *    full, every new byte overwrites the oldest one and start moves forward.
 *    Memory per job is bounded no matter how much a job prints. Rings are
 *    allocated lazily, on a job's first output.
 *
 * 2. SUBSCRIPTIONS for `logs -f` (A5). The pipeline has no "buffer until the
 *    end" anywhere: the worker tails output.log every 500 ms and sends what is
 *    new, logbuf_append() stores it in the ring and immediately queues the same
 *    bytes to every follower, and the client prints them on arrival.
 *    A follow ends when the job becomes terminal (footer "-- Job N finished --"),
 *    when the client sends C_LOGS_STOP (Ctrl+C), or when the client disconnects.
 */
#include "logbuf.h"

#include <stdio.h>
#include <string.h>

#include "deps.h"
#include "msg.h"
#include "names.h"
#include "protocol.h"
#include "sched_api.h"
#include "server.h"
#include "util.h"

#define CAP ((size_t)LOGBUF_BYTES)

/* ================================================================== rings */

typedef struct {
    uint8_t *data;    /* CAP bytes */
    size_t   start;   /* index of the oldest byte */
    size_t   len;     /* bytes stored */
} ring_t;

static ring_t *g_rings[MAX_JOBS + 1];        /* indexed by job id; [0] unused */
static int32_t g_last_worker[MAX_JOBS + 1];  /* worker of the job's latest run (0 = none yet) */

static ring_t *ring_get(uint32_t job_id, bool create)
{
    if (job_id == 0 || job_id > MAX_JOBS)
        return NULL;
    if (!g_rings[job_id] && create) {
        ring_t *r = xcalloc(1, sizeof *r);
        r->data = xmalloc(CAP);
        g_rings[job_id] = r;
    }
    return g_rings[job_id];
}

static void ring_store(ring_t *r, const uint8_t *data, size_t n)
{
    if (n >= CAP) {
        /* More than the whole ring at once: only the last CAP bytes survive. */
        memcpy(r->data, data + (n - CAP), CAP);
        r->start = 0;
        r->len = CAP;
        return;
    }

    /* Write position, then copy in up to two pieces:
     *   [w .. CAP)       the part that fits before the end of the array
     *   [0 .. n - first) the part that wraps around to the front          */
    size_t w = (r->start + r->len) % CAP;
    size_t first = CAP - w < n ? CAP - w : n;
    memcpy(r->data + w, data, first);
    memcpy(r->data, data + first, n - first);

    if (r->len + n <= CAP) {
        r->len += n;                       /* still room: nothing overwritten */
    } else {
        /* We overwrote `over` of the oldest bytes: the oldest byte is now
         * `over` positions further on, and the ring is full. */
        size_t over = r->len + n - CAP;
        r->start = (r->start + over) % CAP;
        r->len = CAP;
    }
}

size_t logbuf_size(uint32_t job_id)
{
    ring_t *r = ring_get(job_id, false);
    return r ? r->len : 0;
}

void logbuf_segments(uint32_t job_id, const uint8_t **p1, size_t *n1,
                     const uint8_t **p2, size_t *n2)
{
    *p1 = *p2 = NULL;
    *n1 = *n2 = 0;
    ring_t *r = ring_get(job_id, false);
    if (!r || r->len == 0)
        return;
    /* Oldest bytes run from start to the end of the array (or to start+len if
     * the content does not wrap); the rest, if any, sits at the front. */
    size_t tail = CAP - r->start;
    *p1 = r->data + r->start;
    *n1 = r->len < tail ? r->len : tail;
    if (r->len > *n1) {
        *p2 = r->data;
        *n2 = r->len - *n1;
    }
}

/* ========================================================== subscriptions */

typedef struct {
    int      conn_id;
    uint32_t job_id;
    bool     skipping;   /* backpressure: dropping data until the client catches up */
} sub_t;

static sub_t *g_subs;
static int    g_nsubs, g_subs_cap;

static int sub_find(int conn_id, uint32_t job_id)
{
    for (int i = 0; i < g_nsubs; i++)
        if (g_subs[i].conn_id == conn_id && g_subs[i].job_id == job_id)
            return i;
    return -1;
}

static void sub_remove_at(int i)
{
    g_subs[i] = g_subs[g_nsubs - 1];      /* order does not matter */
    g_nsubs--;
}

static void send_end(int conn_id, uint32_t job_id, const char *footer)
{
    m_log_end_t e;
    memset(&e, 0, sizeof e);
    e.job_id = job_id;
    strlcpy_osn(e.footer, footer ? footer : "", sizeof e.footer);
    server_send(conn_id, MSG_S_LOG_END, &e);
}

static void send_data(int conn_id, uint32_t job_id, const uint8_t *p, size_t n)
{
    m_log_data_t d = { .job_id = job_id, .data = p, .len = (uint32_t)n };
    server_send(conn_id, MSG_S_LOG_DATA, &d);
}

void logbuf_subscribe(int conn_id, uint32_t job_id)
{
    if (sub_find(conn_id, job_id) >= 0)
        return;
    if (g_nsubs == g_subs_cap) {
        g_subs_cap = g_subs_cap ? 2 * g_subs_cap : 16;
        g_subs = xrealloc(g_subs, (size_t)g_subs_cap * sizeof *g_subs);
    }
    g_subs[g_nsubs++] = (sub_t){ .conn_id = conn_id, .job_id = job_id, .skipping = false };
}

void logbuf_unsubscribe(int conn_id, uint32_t job_id, const char *footer)
{
    int i = sub_find(conn_id, job_id);
    if (i < 0)
        return;
    sub_remove_at(i);
    send_end(conn_id, job_id, footer);
}

void logbuf_drop_conn(int conn_id)
{
    for (int i = 0; i < g_nsubs; ) {
        if (g_subs[i].conn_id == conn_id)
            sub_remove_at(i);              /* do not advance: a new entry moved into i */
        else
            i++;
    }
}

int logbuf_follower_count(uint32_t job_id)
{
    int n = 0;
    for (int i = 0; i < g_nsubs; i++)
        if (g_subs[i].job_id == job_id)
            n++;
    return n;
}

/*
 * Backpressure. A follower that stops reading (a paused terminal, Ctrl+S, a
 * frozen laptop) makes its output buffer in the scheduler grow without bound:
 * the kernel socket buffer fills, conn_flush() writes nothing, and every new
 * S_LOG_DATA would stay in our memory. So above LOGBUF_SKIP_ABOVE bytes of
 * unsent output we stop queueing log data for that follower. Once it has
 * drained below LOGBUF_RESUME_BELOW we tell it, once, that it missed some
 * output and carry on. The ring still has the last 64 KB for a plain `logs`.
 */
static void forward(sub_t *s, const uint8_t *p, size_t n)
{
    size_t pending = server_pending(s->conn_id);
    if (s->skipping) {
        if (pending >= LOGBUF_RESUME_BELOW)
            return;
        static const char notice[] =
            "\n[osn] some output was skipped because this client was reading too slowly\n";
        send_data(s->conn_id, s->job_id, (const uint8_t *)notice, sizeof notice - 1);
        s->skipping = false;
    } else if (pending > LOGBUF_SKIP_ABOVE) {
        s->skipping = true;
        return;
    }
    send_data(s->conn_id, s->job_id, p, n);
}

void logbuf_append(uint32_t job_id, const uint8_t *data, uint32_t len)
{
    if (len == 0)
        return;
    ring_t *r = ring_get(job_id, true);
    if (!r)
        return;
    ring_store(r, data, len);
    for (int i = 0; i < g_nsubs; i++)
        if (g_subs[i].job_id == job_id)
            forward(&g_subs[i], data, len);
}

/* ============================================================ job states */

void logbuf_on_job_state(const job_t *job, job_state_t from, job_state_t to)
{
    if (job->id == 0 || job->id > MAX_JOBS)
        return;

    if (to == JOB_RUNNING && job->worker_id >= 0)
        g_last_worker[job->id] = job->worker_id;

    if (job_state_is_terminal(to)) {
        /*
         * Why no output can follow this footer: the worker sends a job's last
         * W_JOB_OUTPUT BEFORE its W_JOB_DONE, on the same TCP connection, and TCP
         * delivers bytes in order. So by the time Track B handles W_JOB_DONE and
         * reports the terminal state here, every byte of output has already been
         * through logbuf_append() and queued to the followers ahead of this footer.
         * (A cancel of a RUNNING job is the one exception: the job is CANCELLED as
         * soon as the kill is sent, and the dying process's last bytes still reach
         * the ring afterwards, just not the closed follow.)
         */
        char footer[64];
        snprintf(footer, sizeof footer, "-- Job %u finished --", job->id);
        for (int i = 0; i < g_nsubs; ) {
            if (g_subs[i].job_id == job->id) {
                int conn = g_subs[i].conn_id;
                sub_remove_at(i);
                send_end(conn, job->id, footer);
            } else {
                i++;
            }
        }
        return;
    }

    /* The job left its worker without finishing (migrate / preempt / worker
     * lost). It will run again from the start or from a checkpoint, and that
     * run's output goes into the same ring: mark the boundary for readers and
     * followers. LOST -> QUEUED is not marked again. */
    if ((from == JOB_RUNNING && to == JOB_QUEUED) || to == JOB_LOST) {
        int32_t w = job->worker_id >= 0 ? job->worker_id : g_last_worker[job->id];
        char marker[128];
        int n = snprintf(marker, sizeof marker,
                         "\n[osn] --- job left Worker %d; output below is from the next run ---\n",
                         (int)w);
        logbuf_append(job->id, (const uint8_t *)marker, (uint32_t)n);
    }
}

/* Part 2 of sched_api.h: Track B calls this after EVERY job state change.
 * Logs first (a finished job's followers get their footer), then dependencies
 * (jobs waiting on it are released or cancelled, A7). */
void out_job_state_changed(const job_t *job, job_state_t from, job_state_t to)
{
    logbuf_on_job_state(job, from, to);
    deps_on_job_state(job, from, to);
}

/*
 * logbuf.c — one fixed-size ring buffer of output per job (Track A, A2).
 *
 * A ring is an array of LOGBUF_BYTES bytes plus two numbers:
 *   start = index of the oldest stored byte
 *   len   = how many bytes are stored (0..LOGBUF_BYTES)
 * The next byte is written at (start + len) % LOGBUF_BYTES. When the ring is
 * full, every new byte overwrites the oldest one and start moves forward.
 * Memory per job is bounded no matter how much a job prints.
 *
 * Rings are allocated lazily, on a job's first output, so jobs that never
 * print cost one NULL pointer.
 */
#include "logbuf.h"

#include <string.h>

#include "sched_api.h"
#include "util.h"

#define CAP ((size_t)LOGBUF_BYTES)

typedef struct {
    uint8_t *data;    /* CAP bytes */
    size_t   start;   /* index of the oldest byte */
    size_t   len;     /* bytes stored */
} ring_t;

static ring_t *g_rings[MAX_JOBS + 1];   /* indexed by job id; [0] unused */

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

void logbuf_append(uint32_t job_id, const uint8_t *data, uint32_t len)
{
    if (len == 0)
        return;
    ring_t *r = ring_get(job_id, true);
    if (!r)
        return;

    size_t n = len;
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

void logbuf_on_job_state(const job_t *job, job_state_t from, job_state_t to)
{
    (void)job; (void)from; (void)to;    /* A5: end follows, migration marker */
}

/* Part 2 of sched_api.h: Track B calls this after EVERY job state change. */
void out_job_state_changed(const job_t *job, job_state_t from, job_state_t to)
{
    logbuf_on_job_state(job, from, to);
}

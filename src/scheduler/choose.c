/* choose.c — which qualifying worker gets a job (spec 4D, 13 "prefer a worker
 * that already has the program"), and the scheduler's per-worker record of
 * cached binaries (spec 13, scheduler side).
 *
 * Tiebreak (spec 13, Order of Scheduling Decisions step 4):
 *     idle > binary cached > lowest CPU% > fewest running jobs
 * plus a final "lower worker id" so the choice is deterministic (repeatable
 * tests and logs). ONE comparison function decides both WHO wins and WHY, so
 * the logged reason can never disagree with the real decision.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "choose.h"
#include "core.h"
#include "names.h"
#include "log.h"
#include "util.h"

/* Cache misses per job id; reset by sched_init via choose_reset(). */
#define MAX_CACHE_MISSES 3
static uint8_t g_misses[MAX_JOBS + 1];

void choose_reset(void)
{
    memset(g_misses, 0, sizeof g_misses);
}

/* The 3-miss limit is per placement: a job that moves to another worker
 * (migrate, preempt, rescue) gets a fresh count there. */
void choose_job_placed(uint32_t job_id)
{
    if (job_id <= MAX_JOBS)
        g_misses[job_id] = 0;
}

/* ======================================================================
 * The tiebreak
 * ====================================================================== */
typedef enum {
    CRIT_IDLE = 0,   /* (a) 0 running jobs beats busy */
    CRIT_CACHED,     /* (b) has the job's binary beats not (file jobs only) */
    CRIT_CPU,        /* (c) lower CPU load */
    CRIT_JOBS,       /* (d) fewer running jobs */
    CRIT_ID,         /* (e) lower worker id: determinism only */
    CRIT_NONE        /* same worker */
} crit_t;

/* Compare a and b for job j, criterion by criterion, stopping at the FIRST
 * one where they differ (a lexicographic comparison of tuples).
 * Returns < 0 if a is better, > 0 if b is better, 0 if identical.
 * *decided receives the criterion that settled it. */
static int compare_workers(const job_t *j, const worker_t *a, const worker_t *b,
                           crit_t *decided)
{
    /* (a) Idle first: njobs is the scheduler's own, exact, up-to-date
     * knowledge, unlike cpu_load (a 1-minute average from the last heartbeat). */
    bool a_idle = (a->njobs == 0), b_idle = (b->njobs == 0);
    if (a_idle != b_idle) {
        *decided = CRIT_IDLE;
        return a_idle ? -1 : 1;
    }

    /* (b) Cached binary, compared within the idle group and within the busy
     * group (criterion (a) has already tied). Bare PATH commands have no
     * binary to transfer, so this criterion does not apply to them. */
    if (!j->is_bare) {
        bool a_has = worker_has_hash(a, j->hash), b_has = worker_has_hash(b, j->hash);
        if (a_has != b_has) {
            *decided = CRIT_CACHED;
            return a_has ? -1 : 1;
        }
    }

    /* (c) Lower CPU load (spec 4D). */
    if (a->cpu_load != b->cpu_load) {
        *decided = CRIT_CPU;
        return a->cpu_load < b->cpu_load ? -1 : 1;
    }

    /* (d) Fewer running jobs (spec 4D tie rule). */
    if (a->njobs != b->njobs) {
        *decided = CRIT_JOBS;
        return a->njobs < b->njobs ? -1 : 1;
    }

    /* (e) Lower id, so equal workers always produce the same choice. */
    if (a->id != b->id) {
        *decided = CRIT_ID;
        return a->id < b->id ? -1 : 1;
    }

    *decided = CRIT_NONE;
    return 0;
}

/* Index of the best candidate, skipping index `skip` (-1 = skip none). */
static int best_index(const job_t *j, worker_t **cands, int n, int skip)
{
    int best = -1;
    crit_t unused;
    for (int i = 0; i < n; i++) {
        if (i == skip)
            continue;
        if (best < 0 || compare_workers(j, cands[i], cands[best], &unused) < 0)
            best = i;
    }
    return best;
}

worker_t *choose_worker(job_t *j, worker_t **cands, int n, char *why, size_t whylen)
{
    if (why != NULL && whylen > 0)
        why[0] = '\0';
    if (j == NULL || cands == NULL || n <= 0)
        return NULL;
    if (n == 1)
        return cands[0];          /* pass.c logs "(only qualifying worker)" */

    int wi = best_index(j, cands, n, -1);
    int ri = best_index(j, cands, n, wi);   /* runner-up: best of the rest */
    worker_t *win = cands[wi], *run = cands[ri];

    if (why == NULL || whylen == 0)
        return win;

    /* Explain the win by the first criterion where winner and runner-up differ. */
    crit_t c;
    compare_workers(j, win, run, &c);
    switch (c) {
    case CRIT_IDLE:
        snprintf(why, whylen, "%d: idle vs busy", run->id);
        break;
    case CRIT_CACHED:
        /* (a) tied, so both are idle or both are busy: the winner tells us which. */
        snprintf(why, whylen, "%d: binary cached vs not cached, both %s",
                 run->id, win->njobs == 0 ? "idle" : "busy");
        break;
    case CRIT_CPU:
        /* %% prints a literal percent sign. Winner's value first. */
        snprintf(why, whylen, "%d: CPU %u%% vs %u%%", run->id, win->cpu_load, run->cpu_load);
        break;
    case CRIT_JOBS:
        snprintf(why, whylen, "%d: fewer jobs %u vs %u", run->id, win->njobs, run->njobs);
        break;
    case CRIT_ID:
    case CRIT_NONE:
        snprintf(why, whylen, "%d: lower worker id, all else equal", run->id);
        break;
    }
    return win;
}

/* ======================================================================
 * Per-worker set of cached binary hashes
 *
 * This is the scheduler's BELIEF about each worker's cache/ folder. It can be
 * stale (the worker evicted a file, someone deleted it, the worker restarted).
 * It is corrected by W_CACHE_INV (full inventory after registration and after
 * every eviction) and by W_CACHE_MISS (spec 13 "Cases you must handle").
 *
 * w->hashes has type char (*)[HASH_HEX_LEN + 1]: a pointer to arrays of 65
 * chars. So w->hashes[i] is one whole 65-char hash buffer, and an array of
 * `cap` of them takes cap * sizeof *w->hashes bytes.
 * ====================================================================== */
static int find_hash(const worker_t *w, const char *hash)
{
    if (w == NULL || hash == NULL || hash[0] == '\0' || w->hashes == NULL)
        return -1;
    for (int i = 0; i < w->nhashes; i++)
        if (strcmp(w->hashes[i], hash) == 0)
            return i;
    return -1;
}

bool worker_has_hash(const worker_t *w, const char *hash)
{
    return find_hash(w, hash) >= 0;
}

void worker_add_hash(worker_t *w, const char *hash)
{
    if (w == NULL || hash == NULL || hash[0] == '\0' || find_hash(w, hash) >= 0)
        return;                                /* a set: no duplicates */
    if (w->nhashes == w->hashes_cap) {
        /* Double the capacity: amortised O(1) appends. */
        w->hashes_cap = w->hashes_cap ? w->hashes_cap * 2 : 8;
        w->hashes = xrealloc(w->hashes, (size_t)w->hashes_cap * sizeof *w->hashes);
    }
    strlcpy_osn(w->hashes[w->nhashes], hash, sizeof w->hashes[0]);
    w->nhashes++;
}

void worker_remove_hash(worker_t *w, const char *hash)
{
    int i = find_hash(w, hash);
    if (i < 0)
        return;
    /* Order doesn't matter in a set: move the last entry into the hole. */
    if (i != w->nhashes - 1)
        memcpy(w->hashes[i], w->hashes[w->nhashes - 1], sizeof w->hashes[0]);
    w->nhashes--;
}

void worker_clear_hashes(worker_t *w)
{
    if (w == NULL)
        return;
    free(w->hashes);
    /* NULL so a later free (sched_init frees every worker's array) is a no-op
     * instead of a double free. */
    w->hashes = NULL;
    w->nhashes = 0;
    w->hashes_cap = 0;
}

/* ======================================================================
 * Reports from workers
 * ====================================================================== */
void sched_worker_cache_inventory(int32_t wid, const m_cache_inv_t *inv)
{
    worker_t *w = sched_worker(wid);
    if (w == NULL || inv == NULL || w->state == W_DEAD || w->state == W_GONE)
        return;

    /* REPLACE, don't merge: the inventory is the complete list, so anything
     * not in it (evicted, deleted) must stop being believed. */
    worker_clear_hashes(w);
    uint16_t n = inv->n > MAX_INV_HASHES ? MAX_INV_HASHES : inv->n;
    for (uint16_t i = 0; i < n; i++)
        worker_add_hash(w, inv->hash[i]);

    log_line("Worker %d cache inventory: %u binaries", wid, (unsigned)w->nhashes);
}

void sched_worker_cache_miss(int32_t wid, uint32_t job_id, const char *hash)
{
    worker_t *w = sched_worker(wid);
    job_t *j = sched_job(job_id);
    if (w == NULL || hash == NULL)
        return;

    /* Our belief was wrong: forget it, whatever happens to the job. */
    worker_remove_hash(w, hash);
    log_line("Worker %d reports cache miss %.8s... for Job %u", wid, hash, job_id);

    /* Only act for a job this worker still holds and that is still running.
     * If a kill is pending (migrate / preempt), the kill already decides what
     * happens to the job: re-sending START_JOB would start a process we are
     * about to kill. */
    if (j == NULL || j->state != JOB_RUNNING || !core_worker_has_job(w, job_id) ||
        j->kill_pending)
        return;

    if (++g_misses[job_id] >= MAX_CACHE_MISSES) {
        /* Give up: the binary cannot be delivered. Fail the job now and ask the
         * worker to drop it. Its resources stay booked until W_JOB_DONE
         * arrives (pass.c frees them for jobs that are already terminal). */
        j->kill_pending = true;
        j->kill_reason = KILL_CANCEL;
        strlcpy_osn(j->diagnosis, "Binary could not be delivered (3 cache misses)",
                    sizeof j->diagnosis);
        core_job_set_state(j, JOB_FAILED, 0, "binary delivery failed");
        log_tag("ERROR", "Job %u Failed. Diagnosis: %s.", job_id, j->diagnosis);
        out_kill_job(wid, job_id, KILL_CANCEL);
        out_event(j->user, "Job %u FAILED. Reason: %s.", job_id, j->diagnosis);
        return;
    }

    /* Retry: has_binary = false makes Track A send BIN_BEGIN/CHUNK/END and
     * then START_JOB again on the same connection. Spec 13: a missing file
     * does NOT count as a failed attempt, so job->attempt is untouched. */
    log_line("Re-sending %.8s... to Worker %d for Job %u (miss %u of %d)",
             hash, wid, job_id, (unsigned)g_misses[job_id], MAX_CACHE_MISSES);
    out_start_job(wid, j, false);
    /* The binary is now queued ahead of the new START_JOB (TCP keeps order),
     * so believe it is there again for the next job using it. */
    worker_add_hash(w, j->hash);
}

/* pass.c — the scheduling pass (spec 4B, "Order of Scheduling Decisions")
 * and the handling of job start/finish reports from workers.
 *
 * A pass is pure in-memory work over the job and worker tables: no I/O, no
 * waiting. Every message it produces goes through out_*(), which only appends
 * to Track A's per-connection output buffers. So a pass takes microseconds and
 * never makes a status/nodes request wait (spec 4A).
 *
 * Triggers (spec 4A "When to schedule"): submit, job finished, worker joined,
 * heartbeat, dependency released -> pass_request(); plus sched_tick() runs a
 * pass at least once per PASS_MAX_INTERVAL_MS even with no trigger.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pass.h"
#include "core.h"
#include "choose.h"
#include "control.h"
#include "quota.h"
#include "preempt.h"
#include "names.h"
#include "log.h"
#include "util.h"

static bool    g_requested;   /* something relevant happened since the last pass */
static int64_t g_last_run;    /* time of the last pass (for the 1-second rule) */

void pass_reset(void)
{
    g_requested = false;
    g_last_run = core_now();
}

void pass_request(void) { g_requested = true; }

bool pass_due(int64_t now)
{
    return g_requested || now - g_last_run >= PASS_MAX_INTERVAL_MS;
}

/* ======================================================================
 * Step 1 + 2 (before looking at any job): aging and ordering
 * ====================================================================== */

/* Spec 4B aging: every AGING_STEP_MS (10 s) spent QUEUED improves the
 * effective priority by 1, never better than 1. Integer division gives
 * floor(), so a prio-3 job is 3 at 0-9.999 s, 2 at 10-19.999 s, 1 from 20 s.
 * queued_since_ms resets each time the job (re-)enters QUEUED. */
static uint32_t aged_priority(const job_t *j, int64_t now)
{
    int64_t waited = now - j->queued_since_ms;
    if (waited < 0)
        waited = 0;
    int64_t steps = waited / AGING_STEP_MS;
    if ((int64_t)j->spec.prio > steps)
        return j->spec.prio - (uint32_t)steps;
    return 1;
}

static int cmp_i64(int64_t a, int64_t b) { return (a > b) - (a < b); }
static int cmp_u32(uint32_t a, uint32_t b) { return (a > b) - (a < b); }

/* FIFO: strictly submission order. Ties on the millisecond are broken by
 * id, which is also submission order (ids are handed out sequentially). */
static int cmp_fifo(const void *pa, const void *pb)
{
    const job_t *a = *(const job_t *const *)pa;
    const job_t *b = *(const job_t *const *)pb;
    int c = cmp_i64(a->submit_ms, b->submit_ms);
    return c ? c : cmp_u32(a->id, b->id);
}

/* PRIORITY: effective priority (1 = best) first, then the OLDER submission. */
static int cmp_priority(const void *pa, const void *pb)
{
    const job_t *a = *(const job_t *const *)pa;
    const job_t *b = *(const job_t *const *)pb;
    int c = cmp_u32(a->eff_prio, b->eff_prio);
    if (c)
        return c;
    c = cmp_i64(a->submit_ms, b->submit_ms);
    return c ? c : cmp_u32(a->id, b->id);
}

/* ======================================================================
 * Step 3: match
 * ====================================================================== */

/* Does worker w qualify for job j right now? (Order step 3) */
static bool worker_qualifies(const worker_t *w, const job_t *j)
{
    /* Only ALIVE: this excludes SUSPECTED and DEAD (spec 4C), DRAINING
     * (spec 9) and GONE in one comparison. */
    if (w->state != W_ALIVE)
        return false;
    /* Connection already closed but heartbeat timeout not reached yet
     * (decision 6): we could not send it the job anyway. */
    if (!w->conn_open)
        return false;
    if (w->free_cores < j->spec.cores ||
        w->free_ram_mb < j->spec.ram_mb ||
        w->free_gpus < j->spec.gpus)
        return false;
    /* A worker reserved for a preempting job (decision 3) takes only that job,
     * so nothing slips into the cores its victims are freeing. */
    if (w->reserved_for_job != 0 && w->reserved_for_job != j->id)
        return false;
    return true;
}

/* Fill cands with every qualifying worker (ascending id). Returns the count. */
static int match_workers(const job_t *j, worker_t **cands)
{
    int n = 0;
    int nw = sched_worker_count();
    for (int i = 0; i < nw; i++) {
        worker_t *w = sched_worker_at(i);
        if (w != NULL && worker_qualifies(w, j))
            cands[n++] = w;
    }

    /* Spec 14: a migrated job avoids the worker it left, "provided another
     * worker qualifies". So drop it only if it is not the sole candidate. */
    if (j->migrated_from >= 0 && n > 1) {
        for (int i = 0; i < n; i++) {
            if (cands[i]->id == j->migrated_from) {
                memmove(&cands[i], &cands[i + 1], (size_t)(n - i - 1) * sizeof cands[0]);
                n--;
                break;
            }
        }
    }
    return n;
}

/* ======================================================================
 * Step 4: start a job on the chosen worker
 * ====================================================================== */
static bool start_job(job_t *j, worker_t *w, int ncands, const char *why, int64_t now)
{
    /* Log the decision (spec 4D / 7: "every scheduling decision ... and why"). */
    if (ncands == 1)
        log_line("Job %u -> Worker %d (only qualifying worker)", j->id, w->id);
    else if (why != NULL && why[0] != '\0')
        log_line("Job %u -> Worker %d (chosen over %s)", j->id, w->id, why);
    else
        log_line("Job %u -> Worker %d (first of %d qualifying workers)", j->id, w->id, ncands);

    /* Book the resources NOW, not when W_JOB_STARTED arrives: the next job in
     * this same pass must already see these cores as taken. */
    if (core_worker_add_job(w, j) != 0)
        return false;                       /* BUG already logged; job stays QUEUED */

    /* Fresh run: clear the previous attempt's outcome and telemetry. */
    j->start_ms = now;
    j->end_ms = 0;
    j->pid = -1;
    j->migrated_from = -1;                  /* the avoid-this-worker hint is used up */
    j->end_reason = END_NONE;
    j->exit_code = 0;
    j->term_signal = 0;
    j->diagnosis[0] = '\0';
    memset(&j->tel, 0, sizeof j->tel);
    choose_job_placed(j->id);               /* cache-miss count restarts (B3) */

    core_job_set_state(j, JOB_RUNNING, 0, NULL);

    /* Section 13: does the worker already have this binary?
     * After this call Track A queues BIN_BEGIN/CHUNK/END (if needed) and then
     * START_JOB on the worker's connection, in order. So we record the hash as
     * present right away (optimistic): a second job for the same binary on
     * the same worker, even in this same pass, can then say "already cached"
     * because TCP delivers the first transfer before the second START_JOB.
     * If the belief turns out wrong, W_CACHE_MISS corrects it (B3). */
    bool has = j->is_bare || worker_has_hash(w, j->hash);
    if (!j->is_bare && !has)
        worker_add_hash(w, j->hash);

    out_start_job(w->id, j, has);

    if (j->attempt <= 1)
        out_event(j->user, "Job %u RUNNING on Worker %d.", j->id, w->id);
    else
        out_event(j->user, "Job %u (attempt %u) RUNNING on Worker %d.",
                  j->id, j->attempt, w->id);
    return true;
}

/* ======================================================================
 * The pass
 * ====================================================================== */
void pass_run(int64_t now)
{
    /* Clear the trigger at the START: anything that requests a pass while
     * this one runs (e.g. Track A releasing a WAITING job from inside
     * out_job_state_changed) must cause another pass, not be lost. */
    g_requested = false;
    g_last_run = now;

    /* (Before any job) 1. Consider QUEUED jobs only. WAITING jobs are never
     * in the queue list, so they are skipped by construction. */
    int nq = core_queue_count();
    if (nq == 0)
        return;
    job_t **order = xmalloc((size_t)nq * sizeof *order);
    int n = 0;
    for (int i = 0; i < nq; i++) {
        job_t *j = sched_job(core_queue_at(i));
        if (j != NULL && j->state == JOB_QUEUED)
            order[n++] = j;
    }

    sched_algo_t algo = sched_algo();

    /* 2. Aging (PRIORITY only), stored in eff_prio so `status` can show it. */
    for (int i = 0; i < n; i++)
        order[i]->eff_prio = (algo == ALGO_PRIORITY) ? aged_priority(order[i], now)
                                                     : order[i]->spec.prio;

    /* 3. Ordering. We sort a local copy; the queue list itself stays in
     * insertion order. */
    qsort(order, (size_t)n, sizeof *order, algo == ALGO_FIFO ? cmp_fifo : cmp_priority);

    quota_pass_begin(now);          /* snapshot of held cores per user (B6) */
    quota_set_order(order, n);      /* B6 picks the favoured job from this order */

    worker_t *cands[MAX_WORKERS];
    char why[128];

    /* (Then, for each job in that order) */
    for (int i = 0; i < n; i++) {
        job_t *j = order[i];

        /* The snapshot can go stale inside the pass (a callback may have
         * changed this job); only a job that is still QUEUED is considered. */
        if (j->state != JOB_QUEUED)
            continue;

        /* Step 1: preempted job whose priority-1 job hasn't started (B7).
         * A skip, not a "no match": FIFO does NOT stop here. */
        if (preempt_hold_skip(j))
            continue;

        /* Step 2: user quota (B6). Runs BEFORE matching so it can skip a job
         * even if it has higher priority. Also a skip: FIFO does not stop. */
        if (quota_should_skip(j))
            continue;

        /* Step 3: match. */
        int nc = match_workers(j, cands);

        if (nc > 0) {
            /* Step 4: choose one worker (B3 tiebreak) and start the job. */
            why[0] = '\0';
            worker_t *w = choose_worker(j, cands, nc, why, sizeof why);
            if (w != NULL && start_job(j, w, nc, why, now))
                quota_on_job_started(j);   /* held cores grow mid-pass (B6) */
            continue;
        }

        /* Step 5: no worker qualifies.
         * (a) A job SUBMITTED with -prio 1 tries preemption (decision 1:
         *     spec.prio, not the aged eff_prio). */
        if (j->spec.prio == 1)
            preempt_try(j, now);

        /* (b) FIFO: the oldest job blocks everything behind it (head-of-line
         *     blocking). Stop the whole pass. */
        if (algo == ALGO_FIFO)
            break;

        /* (c) PRIORITY: move on to the next job. */
    }

    quota_set_order(NULL, 0);   /* the array is freed now: don't leave B6 a dangling pointer */
    free(order);
}

/* ======================================================================
 * Reports from workers
 * ====================================================================== */
void sched_job_started(int32_t wid, uint32_t job_id, int32_t pid)
{
    worker_t *w = sched_worker(wid);
    job_t *j = sched_job(job_id);
    /* Only the worker that currently holds the job may report on it. */
    if (w == NULL || j == NULL || !core_worker_has_job(w, job_id))
        return;
    j->pid = pid;
    log_line("Job %u started on Worker %d (pid %d)", job_id, wid, pid);
}

/* Copy the worker's diagnosis, dropping trailing dots/spaces so our own
 * "Diagnosis: %s." / "Reason: %s." never print "..". */
static void store_diagnosis(job_t *j, const m_job_done_t *d)
{
    strlcpy_osn(j->diagnosis, d->diagnosis, sizeof j->diagnosis);
    size_t len = strlen(j->diagnosis);
    while (len > 0 && (j->diagnosis[len - 1] == '.' || j->diagnosis[len - 1] == ' '))
        j->diagnosis[--len] = '\0';

    if (len == 0 && d->result != RESULT_COMPLETED) {
        /* Defensive: never report a bare FAILED (spec 5E). */
        snprintf(j->diagnosis, sizeof j->diagnosis, "Failed (%s, exit code %d, signal %d)",
                 end_reason_name((end_reason_t)d->end_reason), d->exit_code, d->term_signal);
    }
}

void sched_job_done(int32_t wid, const m_job_done_t *d)
{
    if (d == NULL)
        return;
    worker_t *w = sched_worker(wid);
    job_t *j = sched_job(d->job_id);

    /* A report from a worker that no longer holds the job is stale: e.g. the
     * worker was declared DEAD, the job was rescued and now runs elsewhere
     * (decision 7). Acting on it would free the wrong worker's cores. */
    if (w == NULL || j == NULL || !core_worker_has_job(w, d->job_id)) {
        log_line("Ignoring stale W_JOB_DONE for Job %u from Worker %d", d->job_id, wid);
        return;
    }

    /* The worker has confirmed the process is gone: only NOW give the
     * cores/RAM/GPUs back (decision 11). */
    core_worker_remove_job(w, j);
    j->pid = -1;
    j->exit_code = d->exit_code;
    j->term_signal = d->term_signal;
    j->end_reason = (end_reason_t)d->end_reason;
    if (d->peak_rss_kb > j->tel.peak_rss_kb)
        j->tel.peak_rss_kb = d->peak_rss_kb;     /* spec 5D: finished job shows peak */
    j->tel.cpu_ms = d->cpu_ms;
    j->tel.rss_kb = 0;                           /* not running any more */

    /* Spec 9: a DRAINING worker that has finished its last job and already
     * closed its connection has left cleanly. Nothing to rescue. */
    if (w->state == W_DRAINING && w->njobs == 0 && !w->conn_open)
        core_worker_set_state(w, W_GONE, "drained and disconnected");

    if (job_state_is_terminal(j->state)) {
        /* Already final, e.g. CANCELLED while running: the state, log and
         * event happened at cancel time. We only needed the resources back.
         * The diagnosis set then ("Cancelled by mdot", "Binary could not be
         * delivered ...") is the real reason, so the worker's "Killed" must
         * not overwrite it. */
        j->kill_pending = false;
        pass_request();
        return;
    }

    /* From here the worker's text is the reason. Store it before the kill
     * branch: control_on_killed_job_done may print j->diagnosis. */
    store_diagnosis(j, d);

    if (j->kill_pending) {
        /* We asked for this kill (migrate / preempt): B5/B7 decide what
         * happens next (usually back to QUEUED without using an attempt). */
        control_on_killed_job_done(j, w, d);
        pass_request();
        return;
    }

    if (d->result == RESULT_COMPLETED) {
        core_job_set_state(j, JOB_COMPLETED, 0, NULL);
        out_event(j->user, "Job %u COMPLETED successfully.", j->id);
    } else {
        core_job_set_state(j, JOB_FAILED, 0, NULL);
        /* The spec's own examples: "Failed." in the [ERROR] log line,
         * "FAILED." in the client event. */
        log_tag("ERROR", "Job %u Failed. Diagnosis: %s.", j->id, j->diagnosis);
        out_event(j->user, "Job %u FAILED. Reason: %s.", j->id, j->diagnosis);
    }

    pass_request();   /* spec 4A: a finished job frees resources -> trigger */
}

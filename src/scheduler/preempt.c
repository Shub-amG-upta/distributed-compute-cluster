/* preempt.c — preemptible jobs (spec 10).
 *
 * When a job SUBMITTED with -prio 1 (decision 1) finds no worker with enough
 * free resources (Order step 5a), look for a worker where killing some
 * -preemptible jobs would free enough, and kill just enough of them.
 *
 *   Victims:      RUNNING, preemptible, no kill already pending; any priority.
 *                 Order: lowest priority first (highest number), then the most
 *                 recently submitted first (decision 2).
 *   Just enough:  take victims greedily in that order until enough is freed,
 *                 then drop any that turned out unnecessary.
 *   Which worker: the one whose victims matter least (spec 10 "starting from
 *                 the lowest priority", applied across the cluster): compare
 *                 the MOST important victim of each plan, the plan whose most
 *                 important victim has the lower priority wins; then fewest
 *                 victims, fewest victim cores, newer submission, lowest id
 *                 (decision 3 as tie-breakers). Without the first rule a
 *                 prio-2 job on worker 1001 was killed while a prio-3 one ran
 *                 on 1002.
 *   The hold:     killed jobs go back to QUEUED but are skipped until the
 *                 priority-1 job has started (Order step 1); otherwise they'd
 *                 grab the freed cores straight back.
 *   Reservation:  victims die asynchronously (their cores are freed only on
 *                 W_JOB_DONE), so the worker is reserved for the priority-1 job
 *                 meanwhile and nothing else slips in.
 *   No attempt:   a preemption is not a fault. SIGKILL means no final
 *                 checkpoint: the victim resumes from its last saved one.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "preempt.h"
#include "core.h"
#include "pass.h"
#include "names.h"
#include "log.h"
#include "util.h"

bool preempt_hold_skip(job_t *j)
{
    return j != NULL && j->preempt_hold;
}

/* Victim order: higher spec.prio number first (= lower priority), then newer
 * submission first, then higher id (deterministic). */
static int cmp_victims(const void *pa, const void *pb)
{
    const job_t *a = *(const job_t *const *)pa;
    const job_t *b = *(const job_t *const *)pb;
    if (a->spec.prio != b->spec.prio)
        return a->spec.prio > b->spec.prio ? -1 : 1;
    if (a->submit_ms != b->submit_ms)
        return a->submit_ms > b->submit_ms ? -1 : 1;
    return a->id > b->id ? -1 : (a->id < b->id ? 1 : 0);
}

/* Would freeing victims[0..n-1], skipping index `skip`, make room for j on w? */
static bool frees_enough(const worker_t *w, const job_t *j, job_t **victims, int n, int skip)
{
    uint64_t c = w->free_cores, r = w->free_ram_mb, g = w->free_gpus;
    for (int i = 0; i < n; i++) {
        if (i == skip)
            continue;
        c += victims[i]->spec.cores;
        r += victims[i]->spec.ram_mb;
        g += victims[i]->spec.gpus;
    }
    /* All three resources must fit, not just cores. */
    return c >= j->spec.cores && r >= j->spec.ram_mb && g >= j->spec.gpus;
}

/* Choose the victims on worker w for job j. Returns how many (0 = this worker
 * can't be made to fit). victims must have room for MAX_JOBS_PER_WORKER. */
static int plan_victims(const worker_t *w, const job_t *j, job_t **victims)
{
    /* Candidates, sorted lowest-priority / newest first. */
    job_t *cands[MAX_JOBS_PER_WORKER];
    int nc = 0;
    for (uint32_t k = 0; k < w->njobs; k++) {
        job_t *v = sched_job(w->jobs[k]);
        if (v != NULL && v->state == JOB_RUNNING && v->spec.preemptible && !v->kill_pending)
            cands[nc++] = v;
    }
    qsort(cands, (size_t)nc, sizeof cands[0], cmp_victims);

    /* Greedy: add victims in that order until enough is freed. */
    int n = 0;
    for (int i = 0; i < nc && !frees_enough(w, j, victims, n, -1); i++)
        victims[n++] = cands[i];
    if (!frees_enough(w, j, victims, n, -1))
        return 0;

    /* Prune ("just enough, and no more"): walk back from the last one added,
     * dropping any victim the others can do without. Example: need 2 cores,
     * victims in order A (1 core), B (2 cores). Greedy takes A then B; without
     * A, B alone frees 2, so A is spared. */
    for (int i = n - 1; i >= 0; i--) {
        if (frees_enough(w, j, victims, n, i)) {
            memmove(&victims[i], &victims[i + 1], (size_t)(n - i - 1) * sizeof victims[0]);
            n--;
        }
    }
    return n;
}

static uint64_t victim_cores(job_t **victims, int n)
{
    uint64_t c = 0;
    for (int i = 0; i < n; i++)
        c += victims[i]->spec.cores;
    return c;
}

/* The most important victim of a plan: lowest prio number (1 = highest);
 * among equals the OLDEST one (killing newer work is preferred). */
static const job_t *top_victim(job_t **victims, int n)
{
    const job_t *top = victims[0];
    for (int i = 1; i < n; i++) {
        const job_t *v = victims[i];
        if (v->spec.prio < top->spec.prio ||
            (v->spec.prio == top->spec.prio && v->submit_ms < top->submit_ms))
            top = v;
    }
    return top;
}

/* Is plan A (on worker wa) better than plan B (on worker wb)? */
static bool plan_better(job_t **a, int na, const worker_t *wa,
                        job_t **b, int nb, const worker_t *wb)
{
    const job_t *ta = top_victim(a, na), *tb = top_victim(b, nb);
    if (ta->spec.prio != tb->spec.prio)
        return ta->spec.prio > tb->spec.prio;          /* its victims matter less */
    if (na != nb)
        return na < nb;                                /* fewer victims */
    uint64_t ca = victim_cores(a, na), cb = victim_cores(b, nb);
    if (ca != cb)
        return ca < cb;                                /* fewer victim cores */
    if (ta->submit_ms != tb->submit_ms)
        return ta->submit_ms > tb->submit_ms;          /* newer work goes first */
    return wa->id < wb->id;                            /* deterministic */
}

bool preempt_try(job_t *j, int64_t now)
{
    if (j == NULL || j->spec.prio != 1)
        return false;   /* decision 1: only jobs submitted with -prio 1 */

    /* A preemption for this job is already in flight (victims still dying):
     * don't kill more on every pass. A reservation counts on a worker that can
     * still take the job: ALIVE, or SUSPECTED (it may come back; preempting a
     * second victim elsewhere would kill a job for nothing). One left on a
     * worker that can never take jobs again must not block this job forever
     * (safety net: core.c clears DRAINING / GONE / DEAD reservations anyway). */
    int nw = sched_worker_count();
    for (int i = 0; i < nw; i++) {
        worker_t *w = sched_worker_at(i);
        if (w != NULL && w->reserved_for_job == j->id &&
            (w->state == W_ALIVE || w->state == W_SUSPECTED))
            return false;
    }

    worker_t *best_w = NULL;
    job_t *best[MAX_JOBS_PER_WORKER];
    int best_n = 0;

    for (int i = 0; i < nw; i++) {
        worker_t *w = sched_worker_at(i);
        if (w == NULL || w->state != W_ALIVE || !w->conn_open || w->reserved_for_job != 0)
            continue;
        /* It can never fit if the worker is too small even when empty. */
        if (w->cores < j->spec.cores || w->ram_mb < j->spec.ram_mb || w->gpus < j->spec.gpus)
            continue;

        job_t *victims[MAX_JOBS_PER_WORKER];
        int n = plan_victims(w, j, victims);
        if (n == 0)
            continue;

        if (best_w == NULL || plan_better(victims, n, w, best, best_n, best_w)) {
            best_w = w;
            best_n = n;
            memcpy(best, victims, (size_t)n * sizeof victims[0]);
        }
    }
    if (best_w == NULL)
        return false;

    for (int i = 0; i < best_n; i++) {
        job_t *v = best[i];
        v->kill_pending = true;
        v->kill_reason = KILL_PREEMPT;
        strlcpy_osn(v->kill_by, j->user, sizeof v->kill_by);
        v->preempt_hold = true;
        v->held_by_job = j->id;
        /* SIGKILL on the worker: no chance to write a final checkpoint. */
        out_kill_job(best_w->id, v->id, KILL_PREEMPT);
        log_line("Preempting Job %u (user %s, prio %u) on Worker %d for Job %u",
                 v->id, v->user, v->spec.prio, best_w->id, j->id);
    }
    best_w->reserved_for_job = j->id;
    return true;
}

void preempt_on_victim_done(job_t *j, worker_t *w)
{
    /* The worker confirmed the kill (or died while killing it, fault.c). */
    j->kill_pending = false;
    j->worker_id = -1;

    char reason[64];
    snprintf(reason, sizeof reason, "preempted for Job %u", j->held_by_job);
    /* Not a fault: attempt unchanged. FORCE: an accepted job is never dropped. */
    core_job_set_state(j, JOB_QUEUED, CORE_FORCE_QUEUE, reason);
    out_event(j->user, "Job %u preempted on Worker %d for priority-1 Job %u; moved back to QUEUED.",
              j->id, w->id, j->held_by_job);
    /* preempt_hold stays set until the priority-1 job starts (if it hasn't). */
    pass_request();
}

void preempt_on_job_state(job_t *j, job_state_t from, job_state_t to)
{
    /* Only a job LEAVING the queue can release a hold: it started, or it was
     * cancelled / failed before starting (spec 10). */
    if (from != JOB_QUEUED)
        return;

    int released = 0;
    uint32_t maxid = sched_max_job_id();
    for (uint32_t id = FIRST_JOB_ID; id <= maxid; id++) {
        job_t *v = sched_job(id);
        /* held_by_job is kept after release so the victim's later event can
         * still name the job it was preempted for; preempt_hold is the flag. */
        if (v != NULL && v->preempt_hold && v->held_by_job == j->id) {
            v->preempt_hold = false;
            released++;
        }
    }
    int nw = sched_worker_count();
    for (int i = 0; i < nw; i++) {
        worker_t *w = sched_worker_at(i);
        if (w != NULL && w->reserved_for_job == j->id) {
            w->reserved_for_job = 0;
            released++;
        }
    }
    if (released > 0) {
        log_line("Released preemption hold for Job %u (%s)", j->id,
                 to == JOB_RUNNING ? "started" : job_state_name(to));
        pass_request();   /* held jobs may now run */
    }
}

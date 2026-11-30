/*
 * ======================================================================
 *  TEST STUB — the real implementation is Track B's src/scheduler/ files (core.c, pass.c, ...)
 * ======================================================================
 *
 * A deliberately small fake of Part 1 of sched_api.h, so the track-a branch
 * links and runs before Merge M1. The root Makefile links this file into
 * ./scheduler only while src/scheduler/core.c does not exist.
 *
 * What it does:
 *   - worker table (ids from FIRST_WORKER_ID) and job table (ids from FIRST_JOB_ID)
 *   - QUEUE_CAPACITY enforced on submit (QUEUED + WAITING)
 *   - sched_tick: FIFO first-fit onto the first ALIVE worker with free resources
 *   - job done / cancel / release / cancel-waiting with the B event strings
 * What it does NOT do: heartbeat timeouts, rescue, priorities, aging, quotas,
 * preemption, migration, cache bookkeeping. Those are Track B's job.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "names.h"
#include "sched_api.h"
#include "util.h"

static sched_algo_t g_algo;

static worker_t g_workers[MAX_WORKERS];
static int      g_nworkers;

static job_t    g_jobs[MAX_JOBS + 1];      /* indexed by job id */
static uint32_t g_max_job_id;

/* --------------------------------------------------------------- basics */

void sched_init(sched_algo_t algo)
{
    /* Silent on purpose: the spec's three startup lines must come first. */
    g_algo = algo;
}

sched_algo_t sched_algo(void) { return g_algo; }

job_t *sched_job(uint32_t job_id)
{
    if (job_id < FIRST_JOB_ID || job_id > g_max_job_id || !g_jobs[job_id].used)
        return NULL;
    return &g_jobs[job_id];
}

uint32_t sched_max_job_id(void) { return g_max_job_id; }

worker_t *sched_worker(int32_t wid)
{
    int idx = wid - FIRST_WORKER_ID;
    if (idx < 0 || idx >= g_nworkers)
        return NULL;
    return &g_workers[idx];
}

int sched_worker_count(void) { return g_nworkers; }

worker_t *sched_worker_at(int idx)
{
    return (idx >= 0 && idx < g_nworkers) ? &g_workers[idx] : NULL;
}

static void set_state(job_t *j, job_state_t to)
{
    job_state_t from = j->state;
    j->state = to;
    out_job_state_changed(j, from, to);
}

/* Remove a job from its worker's list and give the resources back. */
static void release_resources(job_t *j)
{
    worker_t *w = sched_worker(j->worker_id);
    if (!w)
        return;
    for (uint32_t i = 0; i < w->njobs; i++) {
        if (w->jobs[i] == j->id) {
            w->jobs[i] = w->jobs[w->njobs - 1];
            w->njobs--;
            w->free_cores  += j->spec.cores;
            w->free_ram_mb += j->spec.ram_mb;
            w->free_gpus   += j->spec.gpus;
            return;
        }
    }
}

/* -------------------------------------------------------------- workers */

int32_t sched_worker_register(int conn_id, const m_register_t *reg)
{
    if (g_nworkers >= MAX_WORKERS)
        return -1;
    worker_t *w = &g_workers[g_nworkers];
    memset(w, 0, sizeof *w);
    w->used = true;
    w->id = FIRST_WORKER_ID + g_nworkers;
    w->conn_id = conn_id;
    w->conn_open = true;
    w->state = W_ALIVE;
    strlcpy_osn(w->hostname, reg->hostname, sizeof w->hostname);
    w->cores = w->free_cores = reg->cores;
    w->ram_mb = w->free_ram_mb = reg->ram_mb;
    w->gpus = w->free_gpus = reg->gpus;
    w->last_hb_ms = now_ms();
    g_nworkers++;
    return w->id;
}

void sched_worker_heartbeat(int32_t wid, const m_heartbeat_t *hb)
{
    worker_t *w = sched_worker(wid);
    if (!w)
        return;
    w->cpu_load = hb->cpu_load;
    w->last_hb_ms = now_ms();
    for (int i = 0; i < hb->ntel; i++) {
        job_t *j = sched_job(hb->tel[i].job_id);
        if (j && j->state == JOB_RUNNING && j->worker_id == wid)
            j->tel = hb->tel[i].t;
    }
}

void sched_worker_cache_inventory(int32_t wid, const m_cache_inv_t *inv) { (void)wid; (void)inv; }

void sched_worker_cache_miss(int32_t wid, uint32_t job_id, const char *hash)
{
    log_line("(stub) Worker %d reported a cache miss for Job %u (sha256 %.8s...); ignored",
             (int)wid, job_id, hash);
}

void sched_worker_draining(int32_t wid)
{
    worker_t *w = sched_worker(wid);
    if (w && w->state == W_ALIVE) {
        log_line("Worker %d ALIVE -> DRAINING (drain requested)", (int)wid);
        w->state = W_DRAINING;
    }
}

void sched_worker_conn_closed(int32_t wid)
{
    worker_t *w = sched_worker(wid);
    if (!w)
        return;
    w->conn_open = false;
    w->conn_id = -1;
    /* No failure detection in the stub: just stop using the worker. Its jobs stay
     * as they are (the real Track B rescues them via heartbeat timeouts). */
    worker_state_t to = (w->state == W_DRAINING && w->njobs == 0) ? W_GONE : W_DEAD;
    log_line("(stub) Worker %d %s -> %s (connection closed)", (int)wid,
             worker_state_name(w->state), worker_state_name(to));
    w->state = to;
}

/* ---------------------------------------------------------- job reports */

void sched_job_started(int32_t wid, uint32_t job_id, int32_t pid)
{
    job_t *j = sched_job(job_id);
    if (j && j->worker_id == wid)
        j->pid = pid;
}

void sched_job_done(int32_t wid, const m_job_done_t *d)
{
    job_t *j = sched_job(d->job_id);
    if (!j || j->worker_id != wid)
        return;                         /* late report about a job not here */
    if (j->state != JOB_RUNNING && !(j->state == JOB_CANCELLED && j->kill_pending))
        return;

    release_resources(j);
    j->end_ms = now_ms();
    j->exit_code = d->exit_code;
    j->term_signal = d->term_signal;
    j->end_reason = (end_reason_t)d->end_reason;
    j->tel.peak_rss_kb = d->peak_rss_kb;
    j->tel.cpu_ms = d->cpu_ms;
    strlcpy_osn(j->diagnosis, d->diagnosis, sizeof j->diagnosis);

    if (j->state == JOB_CANCELLED) {    /* kill for a cancel has completed (decision 11) */
        j->kill_pending = false;
        return;
    }
    if (d->result == RESULT_COMPLETED) {
        log_line("Job %u RUNNING -> COMPLETED", j->id);
        set_state(j, JOB_COMPLETED);
        out_event(j->user, "Job %u COMPLETED successfully.", j->id);
    } else {
        const char *why = j->diagnosis[0] ? j->diagnosis : end_reason_name(j->end_reason);
        log_tag("ERROR", "Job %u Failed. Diagnosis: %s.", j->id, why);
        set_state(j, JOB_FAILED);
        out_event(j->user, "Job %u FAILED. Reason: %s.", j->id, why);
    }
}

void sched_job_checkpoint(int32_t wid, uint32_t job_id, const uint8_t *data, uint32_t len)
{
    job_t *j = sched_job(job_id);
    if (!j || j->worker_id != wid || len > CKPT_MAX_BYTES)
        return;
    free(j->ckpt);
    j->ckpt = xmalloc(len ? len : 1);
    memcpy(j->ckpt, data, len);         /* data points into the rx buffer: copy it */
    j->ckpt_len = len;
    j->ckpt_seq++;
    j->ckpt_ms = now_ms();
    log_line("Job %u checkpoint #%u (%u bytes) from Worker %d", job_id, j->ckpt_seq, len, (int)wid);
}

/* ------------------------------------------------------ client requests */

submit_status_t sched_submit(const job_spec_t *spec, const char *user,
                             uint32_t *job_id_out, char *err, size_t errlen)
{
    int queued = 0;
    for (uint32_t id = FIRST_JOB_ID; id <= g_max_job_id; id++)
        if (g_jobs[id].used && (g_jobs[id].state == JOB_QUEUED || g_jobs[id].state == JOB_WAITING))
            queued++;
    if (queued >= QUEUE_CAPACITY)
        return SUBMIT_QUEUE_FULL;
    if (g_max_job_id + 1 > MAX_JOBS) {
        snprintf(err, errlen, "job table is full");
        return SUBMIT_INVALID;
    }

    uint32_t id = g_max_job_id < FIRST_JOB_ID ? FIRST_JOB_ID : g_max_job_id + 1;
    g_max_job_id = id;
    job_t *j = &g_jobs[id];
    memset(j, 0, sizeof *j);
    j->used = true;
    j->id = id;
    strlcpy_osn(j->user, user, sizeof j->user);
    j->spec = *spec;
    j->is_bare = strchr(spec->path, '/') == NULL;
    const char *base = strrchr(spec->path, '/');
    strlcpy_osn(j->name, base ? base + 1 : spec->path, sizeof j->name);
    strlcpy_osn(j->hash, spec->hash, sizeof j->hash);
    j->bin_size = spec->bin_size;
    j->cron_id = spec->cron_id;
    j->cron_run = spec->cron_run;
    j->submit_ms = j->queued_since_ms = now_ms();
    j->eff_prio = spec->prio;
    j->attempt = 1;
    j->worker_id = -1;
    j->migrated_from = -1;
    j->pid = -1;
    j->state = spec->ndeps > 0 ? JOB_WAITING : JOB_QUEUED;

    log_line("Job %u SUBMITTED by %s", id, user);
    *job_id_out = id;
    return SUBMIT_OK;
}

int sched_cancel(uint32_t job_id, const char *by_user, char *msg, size_t msglen)
{
    job_t *j = sched_job(job_id);
    if (!j) {
        snprintf(msg, msglen, "[Client] Error: no such job %u.\n", job_id);
        return -1;
    }
    job_state_t from = j->state;
    if (from == JOB_QUEUED || from == JOB_WAITING) {
        log_line("Job %u %s -> CANCELLED (requested by %s)", job_id, job_state_name(from), by_user);
    } else if (from == JOB_RUNNING && !j->kill_pending) {
        j->kill_pending = true;
        j->kill_reason = KILL_CANCEL;
        strlcpy_osn(j->kill_by, by_user, sizeof j->kill_by);
        out_kill_job(j->worker_id, job_id, KILL_CANCEL);
        log_line("Job %u RUNNING -> CANCELLED (kill sent, requested by %s)", job_id, by_user);
    } else {
        snprintf(msg, msglen, "[Client] Error: Job %u cannot be cancelled (it is %s).\n",
                 job_id, job_state_name(from));
        return -1;
    }
    set_state(j, JOB_CANCELLED);
    out_event(j->user, "Job %u %s -> CANCELLED (requested by %s).", job_id,
              job_state_name(from), by_user);
    snprintf(msg, msglen, "[Client] Job %u cancelled.\n", job_id);
    return 0;
}

int sched_migrate(uint32_t job_id, const char *by_user, char *msg, size_t msglen)
{
    (void)job_id; (void)by_user;
    snprintf(msg, msglen, "[Client] Error: migrate is not supported in the stub.\n");
    return -1;
}

int sched_release_waiting(uint32_t job_id)
{
    job_t *j = sched_job(job_id);
    if (!j || j->state != JOB_WAITING)
        return -1;
    j->queued_since_ms = now_ms();
    log_line("Job %u WAITING -> QUEUED", job_id);
    set_state(j, JOB_QUEUED);
    return 0;
}

int sched_cancel_waiting(uint32_t job_id, const char *why)
{
    job_t *j = sched_job(job_id);
    if (!j || j->state != JOB_WAITING)
        return -1;
    strlcpy_osn(j->diagnosis, why ? why : "", sizeof j->diagnosis);
    log_line("Job %u WAITING -> CANCELLED (%s)", job_id, why ? why : "");
    set_state(j, JOB_CANCELLED);
    return 0;
}

/* ----------------------------------------------------------------- time */

static bool fits(const worker_t *w, const job_t *j)
{
    return w->state == W_ALIVE && w->conn_open && w->njobs < MAX_JOBS_PER_WORKER &&
           w->free_cores >= j->spec.cores && w->free_ram_mb >= j->spec.ram_mb &&
           w->free_gpus >= j->spec.gpus;
}

void sched_tick(int64_t now)
{
    /* FIFO first-fit: jobs in id (= submission) order, first worker that fits. */
    for (uint32_t id = FIRST_JOB_ID; id <= g_max_job_id; id++) {
        job_t *j = &g_jobs[id];
        if (!j->used || j->state != JOB_QUEUED)
            continue;
        for (int k = 0; k < g_nworkers; k++) {
            worker_t *w = &g_workers[k];
            if (!fits(w, j))
                continue;
            w->free_cores  -= j->spec.cores;
            w->free_ram_mb -= j->spec.ram_mb;
            w->free_gpus   -= j->spec.gpus;
            w->jobs[w->njobs++] = j->id;
            j->worker_id = w->id;
            j->start_ms = now;
            log_line("Job %u QUEUED -> RUNNING on Worker %d (stub first-fit)", j->id, (int)w->id);
            set_state(j, JOB_RUNNING);
            out_start_job(w->id, j, false);
            if (j->attempt > 1)
                out_event(j->user, "Job %u (attempt %u) RUNNING on Worker %d.", j->id, j->attempt, (int)w->id);
            else
                out_event(j->user, "Job %u RUNNING on Worker %d.", j->id, (int)w->id);
            break;
        }
    }
}

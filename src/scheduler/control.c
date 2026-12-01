/* control.c — user requests that stop jobs (cancel, spec 5C; migrate,
 * spec 14), what happens when the worker confirms such a kill, and the
 * per-job checkpoint store (spec 14 "What the platform does").
 *
 * Kill protocol: we send S_KILL_JOB, the worker kills the process and later
 * reports W_JOB_DONE. A job's cores stay booked until that report (decision
 * 11), so a core is never given to a new job while the old process is still
 * dying.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "control.h"
#include "core.h"
#include "pass.h"
#include "preempt.h"
#include "names.h"
#include "log.h"
#include "util.h"

/* ======================================================================
 * cancel
 * ====================================================================== */
int sched_cancel(uint32_t job_id, const char *by_user, char *msg, size_t msglen)
{
    char scratch[8];
    if (msg == NULL || msglen == 0) {   /* caller doesn't want the reply text */
        msg = scratch;
        msglen = sizeof scratch;
    }
    job_t *j = sched_job(job_id);
    const char *by = by_user ? by_user : "?";

    if (j == NULL) {
        snprintf(msg, msglen, "[Client] Error: no such job %u.\n", job_id);
        return -1;
    }
    if (job_state_is_terminal(j->state)) {
        snprintf(msg, msglen, "[Client] Error: Job %u is already %s.\n",
                 job_id, job_state_name(j->state));
        return -1;
    }

    job_state_t from = j->state;
    char reason[64];
    snprintf(reason, sizeof reason, "requested by %s", by);

    if (from != JOB_RUNNING) {
        /* QUEUED or WAITING (LOST is transient and never seen here): nothing
         * is running, so removing it from the queue is the whole job.
         * core.c logs "Job N QUEUED -> CANCELLED (requested by mdot)". */
        snprintf(j->diagnosis, sizeof j->diagnosis, "Cancelled by %s", by);
        core_job_set_state(j, JOB_CANCELLED, 0, reason);
        out_event(j->user, "Job %u %s -> CANCELLED (requested by %s).",
                  job_id, job_state_name(from), by);
        snprintf(msg, msglen, "[Client] Job %u cancelled (was %s).\n",
                 job_id, job_state_name(from));
        return 0;
    }

    /* RUNNING: CANCELLED right away (the user sees it at once), but the job
     * stays in the worker's list, holding its cores, until W_JOB_DONE. If a
     * migrate/preempt kill was already pending we still send KILL_CANCEL:
     * on the worker it escalates a migrate's SIGTERM grace to SIGKILL. */
    j->kill_pending = true;
    j->kill_reason = KILL_CANCEL;
    strlcpy_osn(j->kill_by, by, sizeof j->kill_by);
    snprintf(j->diagnosis, sizeof j->diagnosis, "Cancelled by %s", by);
    core_job_set_state(j, JOB_CANCELLED, CORE_NOLOG, NULL);
    log_line("Job %u RUNNING -> CANCELLED (kill sent, requested by %s)", job_id, by);
    out_kill_job(j->worker_id, job_id, KILL_CANCEL);
    out_event(j->user, "Job %u RUNNING -> CANCELLED (requested by %s).", job_id, by);
    snprintf(msg, msglen, "[Client] Kill sent to Worker %d; Job %u cancelled.\n",
             j->worker_id, job_id);
    return 0;
}

/* ======================================================================
 * migrate
 * ====================================================================== */
int sched_migrate(uint32_t job_id, const char *by_user, char *msg, size_t msglen)
{
    char scratch[8];
    if (msg == NULL || msglen == 0) {   /* caller doesn't want the reply text */
        msg = scratch;
        msglen = sizeof scratch;
    }
    job_t *j = sched_job(job_id);
    const char *by = by_user ? by_user : "?";

    if (j == NULL) {
        snprintf(msg, msglen, "[Client] Error: no such job %u.\n", job_id);
        return -1;
    }
    if (j->state != JOB_RUNNING) {
        snprintf(msg, msglen, "[Client] Error: Job %u is not RUNNING (state %s).\n",
                 job_id, job_state_name(j->state));
        return -1;
    }
    if (j->kill_pending) {
        snprintf(msg, msglen, "[Client] Error: Job %u is already being stopped.\n", job_id);
        return -1;
    }

    /* The worker sends SIGTERM (the job may write one last checkpoint), then
     * SIGKILL 2 s later. The state stays RUNNING until W_JOB_DONE arrives
     * (decision 12): the process really is still running until then. */
    j->kill_pending = true;
    j->kill_reason = KILL_MIGRATE;
    strlcpy_osn(j->kill_by, by, sizeof j->kill_by);
    out_kill_job(j->worker_id, job_id, KILL_MIGRATE);
    log_line("Job %u migration requested by %s: SIGTERM on Worker %d, SIGKILL after 2s",
             job_id, by, j->worker_id);

    if (j->ckpt_seq > 0)
        snprintf(msg, msglen,
                 "[Client] Migrating Job %u off Worker %d. It will resume from checkpoint #%u.\n",
                 job_id, j->worker_id, j->ckpt_seq);
    else
        snprintf(msg, msglen,
                 "[Client] Migrating Job %u off Worker %d. It has no checkpoint yet; "
                 "it will restart from the beginning.\n",
                 job_id, j->worker_id);
    return 0;
}

void control_finish_migration(job_t *j, worker_t *w, const char *reason)
{
    j->kill_pending = false;
    j->worker_id = -1;
    /* Spec 14: avoid this worker next time, if another one qualifies. */
    j->migrated_from = w->id;
    /* Not a fault: attempt unchanged. FORCE: never dropped, even above 1024. */
    core_job_set_state(j, JOB_QUEUED, CORE_FORCE_QUEUE, reason);

    /* The final checkpoint arrived before W_JOB_DONE on the same TCP stream,
     * so ckpt_seq is already the newest one. */
    if (j->ckpt_seq > 0)
        out_event(j->user,
                  "Job %u stopped on Worker %d and moved back to QUEUED; "
                  "it resumes from checkpoint #%u.", j->id, w->id, j->ckpt_seq);
    else
        out_event(j->user,
                  "Job %u stopped on Worker %d and moved back to QUEUED; "
                  "it restarts from the beginning (no checkpoint).", j->id, w->id);
    pass_request();
}

/* ======================================================================
 * W_JOB_DONE for a job we asked to kill (called from pass.c)
 * ====================================================================== */
void control_on_killed_job_done(job_t *j, worker_t *w, const m_job_done_t *d)
{
    /* The job finished by itself inside the grace period: that's a success. */
    if (d->result == RESULT_COMPLETED) {
        j->kill_pending = false;
        core_job_set_state(j, JOB_COMPLETED, 0, "finished before the kill");
        out_event(j->user, "Job %u COMPLETED successfully.", j->id);
        return;
    }

    if (j->kill_reason == KILL_MIGRATE) {
        char reason[64];
        snprintf(reason, sizeof reason, "migrated off Worker %d", w->id);
        control_finish_migration(j, w, reason);
        return;
    }

    if (j->kill_reason == KILL_PREEMPT) {
        preempt_on_victim_done(j, w);
        return;
    }

    /* Anything else is unexpected; fail it rather than leave it stuck. */
    j->kill_pending = false;
    core_job_set_state(j, JOB_FAILED, 0, NULL);
    log_tag("ERROR", "Job %u Failed. Diagnosis: %s.", j->id, j->diagnosis);
    out_event(j->user, "Job %u FAILED. Reason: %s.", j->id, j->diagnosis);
}

/* ======================================================================
 * Checkpoint store
 * ====================================================================== */
void sched_job_checkpoint(int32_t wid, uint32_t job_id, const uint8_t *data, uint32_t len)
{
    worker_t *w = sched_worker(wid);
    job_t *j = sched_job(job_id);

    /* Only the worker that holds the job (running, or with a kill pending:
     * the final checkpoint arrives just before W_JOB_DONE) may update it.
     * A late checkpoint from a worker that lost the job is ignored. */
    if (w == NULL || j == NULL || !core_worker_has_job(w, job_id))
        return;
    /* A final job never runs again (e.g. migrate, then cancel: the job's last
     * checkpoint still arrives before W_JOB_DONE). Storing it would allocate
     * memory on a finished job that nothing ever frees. */
    if (job_state_is_terminal(j->state))
        return;
    if (len > CKPT_MAX_BYTES) {
        log_line("Job %u checkpoint too large (%u bytes), ignored", job_id, len);
        return;
    }
    if (len == 0 || data == NULL)
        return;   /* an empty state file is not a checkpoint */

    /* Copy: `data` points into Track A's receive buffer and is only valid
     * until the next read on that connection. */
    uint8_t *copy = xmalloc(len);
    memcpy(copy, data, len);
    free(j->ckpt);
    j->ckpt = copy;
    j->ckpt_len = len;
    j->ckpt_seq++;               /* "#5" = the 5th checkpoint received */
    j->ckpt_ms = core_now();     /* for "age" in status */

    log_line("Job %u checkpoint #%u (%u bytes) from Worker %d", job_id, j->ckpt_seq, len, wid);
    /* Track A's out_start_job sends j->ckpt first whenever the job starts
     * again anywhere (after migrate, preempt or a dead worker). The store
     * survives attempts: nothing here clears it. */
}

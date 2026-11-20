/* pass.c — the scheduling pass and job start/finish handling.
 * B1 PLACEHOLDER: the trigger logic is final; pass_run() and the job reports
 * are minimal stand-ins that B2 replaces. */
#include <string.h>

#include "pass.h"
#include "core.h"
#include "control.h"
#include "names.h"
#include "log.h"
#include "util.h"

static bool    g_requested;   /* something relevant happened since the last pass */
static int64_t g_last_run;    /* core_now() of the last pass */

void pass_reset(void)
{
    g_requested = false;
    g_last_run = core_now();
}

void pass_request(void) { g_requested = true; }

bool pass_due(int64_t now)
{
    /* spec 4A: on every trigger, and at least once per second regardless. */
    return g_requested || now - g_last_run >= PASS_MAX_INTERVAL_MS;
}

void pass_run(int64_t now)
{
    /* PLACEHOLDER: replaced in B2 (order, match, choose, start). */
    g_requested = false;
    g_last_run = now;
}

void sched_job_started(int32_t wid, uint32_t job_id, int32_t pid)
{
    /* PLACEHOLDER: replaced in B2 */
    worker_t *w = sched_worker(wid);
    job_t *j = sched_job(job_id);
    if (w == NULL || j == NULL || !core_worker_has_job(w, job_id))
        return;                                    /* stale report */
    j->pid = pid;
}

void sched_job_done(int32_t wid, const m_job_done_t *d)
{
    /* PLACEHOLDER: replaced in B2 (events, [ERROR] line) */
    if (d == NULL)
        return;
    worker_t *w = sched_worker(wid);
    job_t *j = sched_job(d->job_id);
    if (w == NULL || j == NULL || !core_worker_has_job(w, d->job_id)) {
        log_line("Ignoring stale W_JOB_DONE for Job %u from Worker %d", d->job_id, wid);
        return;
    }

    core_worker_remove_job(w, j);                  /* resources freed on confirmation */
    j->pid = -1;
    j->exit_code = d->exit_code;
    j->term_signal = d->term_signal;
    j->end_reason = (end_reason_t)d->end_reason;
    strlcpy_osn(j->diagnosis, d->diagnosis, sizeof j->diagnosis);

    if (job_state_is_terminal(j->state)) {         /* e.g. cancelled while running */
        j->kill_pending = false;
    } else if (j->kill_pending) {
        control_on_killed_job_done(j, w, d);
    } else {
        core_job_set_state(j, d->result == RESULT_COMPLETED ? JOB_COMPLETED : JOB_FAILED,
                           0, NULL);
    }
    pass_request();                                /* spec 4A: a finished job is a trigger */
}

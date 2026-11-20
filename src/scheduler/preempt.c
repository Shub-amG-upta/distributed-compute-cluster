/* preempt.c — preemption: victim selection, hold, reservation.
 * B1 PLACEHOLDER: replaced in B7. */
#include "preempt.h"
#include "core.h"

bool preempt_hold_skip(job_t *j)
{
    /* PLACEHOLDER: replaced in B7 */
    return false;
}

bool preempt_try(job_t *j, int64_t now)
{
    /* PLACEHOLDER: replaced in B7 */
    return false;
}

void preempt_on_victim_done(job_t *j, worker_t *w)
{
    /* PLACEHOLDER: replaced in B7 (event, hold kept until the holder starts) */
    j->kill_pending = false;
    j->worker_id = -1;
    /* A preemption is not a fault: re-queue without using an attempt, and
     * never drop it even above the cap. */
    core_job_set_state(j, JOB_QUEUED, CORE_FORCE_QUEUE, "preempted");
}

void preempt_on_job_state(job_t *j, job_state_t from, job_state_t to)
{
    /* PLACEHOLDER: replaced in B7 (release hold/reservation when holder leaves QUEUED) */
}

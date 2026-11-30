/* control.c — cancel, migrate, checkpoint store.
 * B1 PLACEHOLDER: replaced in B5. */
#include "control.h"
#include "core.h"
#include "util.h"

int sched_cancel(uint32_t job_id, const char *by_user, char *msg, size_t msglen)
{
    /* PLACEHOLDER: replaced in B5 */
    if (msg != NULL && msglen > 0)
        strlcpy_osn(msg, "[Client] Error: not implemented yet.\n", msglen);
    return -1;
}

int sched_migrate(uint32_t job_id, const char *by_user, char *msg, size_t msglen)
{
    /* PLACEHOLDER: replaced in B5 */
    if (msg != NULL && msglen > 0)
        strlcpy_osn(msg, "[Client] Error: not implemented yet.\n", msglen);
    return -1;
}

void sched_job_checkpoint(int32_t wid, uint32_t job_id, const uint8_t *data, uint32_t len)
{
    /* PLACEHOLDER: replaced in B5 (keep the latest checkpoint per job) */
}

void control_on_killed_job_done(job_t *j, worker_t *w, const m_job_done_t *d)
{
    /* PLACEHOLDER: replaced in B5 (migrate -> QUEUED, preempt -> preempt.c) */
    j->kill_pending = false;
    core_job_set_state(j, JOB_FAILED, 0, "killed");
}

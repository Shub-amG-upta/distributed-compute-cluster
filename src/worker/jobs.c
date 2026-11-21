/* Job handling on the worker. C1: stubs only, so main.c's dispatch is final. */
#include "jobs.h"
#include "log.h"

void jobs_on_start(const m_start_job_t *s)
{
    /* STUB: C2 (sandboxed launch) */
    log_line("received S_START_JOB for Job %u (%s) (handled in C2)", s->job_id, s->cmd);
}

void jobs_on_kill(const m_kill_job_t *k)
{
    /* STUB: C4 (kill handling) */
    log_line("received S_KILL_JOB for Job %u (handled in C4)", k->job_id);
}

void jobs_reap(void)
{
    /* STUB: C3 (wait4 loop with WNOHANG). No children exist before C2. */
}

void jobs_kill_all_silently(void)
{
    /* STUB: C4 (killpg SIGKILL each job, reap it, remove its dir, free the slot).
     * No jobs can exist before C2. */
}

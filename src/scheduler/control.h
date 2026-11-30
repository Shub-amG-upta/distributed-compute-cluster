/* control.h — cancel, migrate, checkpoint store (B5). */
#ifndef OSN_CONTROL_H
#define OSN_CONTROL_H
#include "sched_api.h"

/* pass.c calls this when W_JOB_DONE arrives for a job with kill_pending set
 * that is not already terminal (resources have just been freed). */
void control_on_killed_job_done(job_t *j, worker_t *w, const m_job_done_t *d);

/* Finish a migration off worker w: back to QUEUED (forced, no attempt used),
 * remember w as migrated_from, and tell the owner where it resumes from.
 * Used when the worker confirms the kill (here) and when the worker dies
 * while the migration is in flight (fault.c). */
void control_finish_migration(job_t *j, worker_t *w, const char *reason);

/* sched_cancel / sched_migrate / sched_job_checkpoint are defined in control.c. */
#endif

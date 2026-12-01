/* Job handling on the worker: S_START_JOB, S_KILL_JOB, reaping, kill-all.
 * C1 only provides stubs so the event loop can be wired up now; later days
 * replace the bodies (C2: start, C3: reap, C4: kill + kill-all). */
#ifndef OSN_JOBS_H
#define OSN_JOBS_H
#include "protocol.h"

void jobs_on_start(const m_start_job_t *s);   /* C2 */
void jobs_on_kill(const m_kill_job_t *k);     /* C4 */
void jobs_reap(void);                         /* C3: wait4 loop on SIGCHLD and every tick */
void jobs_kill_all_silently(void);            /* C4: on disconnect and SIGTERM, no W_JOB_DONE */
void jobs_on_binary_stored(const char *hash); /* C6: start jobs that were waiting for it */

#endif

/* -depends-on and -group (spec §8). Track A, A7. */
#ifndef OSN_DEPS_H
#define OSN_DEPS_H
#include <stddef.h>
#include "types.h"

/* Parse "1,2,g3" into spec->deps / spec->ndeps. Job ids must exist; a group
 * must have at least one member and is expanded to its CURRENT members (spec:
 * groups are resolved at submit time). Duplicates are removed.
 * Returns 0, or -1 with a message (no "[Client] Error: " prefix) in err. */
int  deps_resolve(const char *text, job_spec_t *spec, char *err, size_t errlen);

/* Record a newly submitted job (normal submit or cron copy): its group
 * membership and, for each dependency, the reverse edge dep -> job. */
void deps_note_job(const job_t *job);

/* Right after a WAITING job was submitted: cancel it if a dependency already
 * failed, release it if all dependencies already completed, else leave it. */
void deps_after_submit(uint32_t job_id);

/* Called for every job state change (via out_job_state_changed). It only
 * records the change on a worklist; deps_drain() does the work. */
void deps_on_job_state(const job_t *job, job_state_t from, job_state_t to);

/* Release or cancel the jobs waiting on recorded changes, cascading until the
 * worklist is empty. Called by the event loop after each frame and tick, i.e.
 * after Track B has returned (never from inside one of its callbacks). */
void deps_drain(void);

/* Why a job was cancelled by a dependency ("dependency Job 8 FAILED"), or NULL. */
const char *deps_cancel_reason(uint32_t job_id);

#endif /* OSN_DEPS_H */

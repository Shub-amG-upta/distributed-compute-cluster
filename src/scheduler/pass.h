/* pass.h — the scheduling pass and job start/finish handling (B2). */
#ifndef OSN_PASS_H
#define OSN_PASS_H
#include <stdbool.h>
#include <stdint.h>
#include "sched_api.h"

void pass_reset(void);              /* called by sched_init: forget trigger state */
void pass_request(void);            /* something relevant happened: run a pass soon */
/* True if a pass was requested, or none has run for PASS_MAX_INTERVAL_MS
 * (spec 4A: "at least once per second regardless"). */
bool pass_due(int64_t now);
void pass_run(int64_t now);         /* run ONE pass (Order of Scheduling Decisions) */

/* sched_job_started / sched_job_done (sched_api.h) are defined in pass.c. */
#endif

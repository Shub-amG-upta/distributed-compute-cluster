/* preempt.h — preemption: victims, hold, reservation (B7). */
#ifndef OSN_PREEMPT_H
#define OSN_PREEMPT_H
#include <stdbool.h>
#include <stdint.h>
#include "sched_api.h"

bool preempt_hold_skip(job_t *j);                    /* Order step 1 */
bool preempt_try(job_t *j, int64_t now);             /* Order step 5a (spec.prio == 1) */
void preempt_on_victim_done(job_t *j, worker_t *w);  /* victim's kill confirmed / worker died */
void preempt_on_job_state(job_t *j, job_state_t from, job_state_t to);
#endif

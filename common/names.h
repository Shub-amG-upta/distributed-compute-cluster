/* Enum -> string helpers used in logs, events and rendering. */
#ifndef OSN_NAMES_H
#define OSN_NAMES_H
#include "types.h"

const char *job_state_name(job_state_t s);       /* "QUEUED", "FAILED_PERMANENT", ... */
const char *worker_state_name(worker_state_t s); /* "ALIVE", "DRAINING", ... */
const char *end_reason_name(end_reason_t r);     /* "EXITED", "TIMEOUT", ... */
const char *algo_name(sched_algo_t a);           /* "FIFO", "PRIORITY" */
const char *kill_reason_name(kill_reason_t k);   /* "CANCEL", "PREEMPT", "MIGRATE" */

/* true for COMPLETED, FAILED, CANCELLED, FAILED_PERMANENT */
bool job_state_is_terminal(job_state_t s);

#endif

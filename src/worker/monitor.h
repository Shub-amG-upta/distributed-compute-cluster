/* The worker's 500 ms tick: output tailing, wall-clock deadlines, the macOS RSS
 * limit, telemetry (C4) and checkpoint polling (C7). */
#ifndef OSN_MONITOR_H
#define OSN_MONITOR_H
#include <stdbool.h>
#include <stdint.h>
#include "wjobs.h"

void monitor_tick(int64_t now);             /* called every WORKER_TICK_MS by main.c */

/* Send whatever is new in the job's output.log as W_JOB_OUTPUT frames.
 * final = true: the job has ended; read to the end (job_finish). */
void monitor_send_output(wjob_t *w, bool final);

/* Earliest wall-clock deadline of a running job that hasn't been killed for it
 * yet, or INT64_MAX. main.c wakes poll() at that moment so timeouts are precise
 * instead of rounded up to the next 500 ms tick. */
int64_t monitor_next_deadline(void);
void    monitor_enforce_deadlines(int64_t now);

#endif

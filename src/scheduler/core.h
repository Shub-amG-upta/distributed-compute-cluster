/* core.h — Track B internal API: job/worker tables, state machines, bounded queue.
 *
 * Not part of the A<->B contract (that is sched_api.h). Only Track B modules
 * (core, pass, choose, fault, control, quota, preempt) and Track B unit tests
 * include this header.
 */
#ifndef OSN_CORE_H
#define OSN_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include "sched_api.h"

/* ---------- flags for core_job_set_state ---------- */
/* The scheduler itself is re-queuing an already-accepted job (rescue, migrate,
 * preempt). Such jobs must never be dropped, so they may exceed QUEUE_CAPACITY
 * (spec 4A). Client submissions never pass this flag. */
#define CORE_FORCE_QUEUE  0x1
/* Don't print the generic "Job N A -> B" line; the caller prints a combined
 * line itself (e.g. "Job 2 RUNNING -> LOST -> QUEUED"). */
#define CORE_NOLOG        0x2

/* ---------- clock ---------- */
/* Every Track B module reads time through core_now(), never now_ms() directly,
 * so unit tests can inject a fake clock and "wait" 20 s instantly. */
int64_t core_now(void);
void    sched_test_set_clock(int64_t (*fn)(void));   /* NULL = real clock */

/* ---------- state machines ---------- */
/* The ONLY way to change a job's state after creation. Checks the transition
 * table, maintains the queue list and admitted count, logs, then notifies the
 * quota/preempt hooks and Track A. Returns 0, or -1 (state unchanged). */
int core_job_set_state(job_t *j, job_state_t to, int flags, const char *reason);

/* The ONLY way to change a worker's state after registration. Logs
 * "Worker %d FROM -> TO (reason)". Returns 0, or -1 (state unchanged). */
int core_worker_set_state(worker_t *w, worker_state_t to, const char *reason);

/* ---------- the queue ---------- */
int      core_queue_count(void);       /* jobs currently QUEUED */
uint32_t core_queue_at(int i);         /* insertion order; 0 if out of range */
int      core_admitted_count(void);    /* jobs in QUEUED or WAITING (the 1024 cap) */

/* ---------- per-worker job lists (resource accounting) ---------- */
/* Book the job's cores/RAM/GPUs on w and record it in w->jobs.
 * Returns -1 (nothing changed) if w lacks free resources or its list is full. */
int  core_worker_add_job(worker_t *w, job_t *j);
/* Give the resources back and drop the id from w->jobs. -1 if not there. */
int  core_worker_remove_job(worker_t *w, job_t *j);
/* True iff job_id currently books resources on w. This, not job->worker_id,
 * is the authority for "does this worker hold this job" (stale-report checks). */
bool core_worker_has_job(const worker_t *w, uint32_t job_id);
/* Distinct owners of the jobs in w's list (for SUSPECTED/DEAD warnings). */
int  core_users_of_worker(const worker_t *w, char users[][USERNAME_MAX], int max);

#endif /* OSN_CORE_H */

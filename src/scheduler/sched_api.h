#ifndef OSN_SCHED_API_H
#define OSN_SCHED_API_H
#include <stdbool.h>
#include <stddef.h>
#include "types.h"
#include "protocol.h"

/* =======================================================================
 * PART 1 — implemented by TRACK B (core.c, pass.c, choose.c, fault.c,
 *          control.c, quota.c, preempt.c); called by TRACK A.
 * Everything runs on the scheduler's single event-loop thread. Nothing blocks.
 * ======================================================================= */
void         sched_init(sched_algo_t algo);
sched_algo_t sched_algo(void);

/* workers */
int32_t sched_worker_register(int conn_id, const m_register_t *reg); /* new id (1001, 1002, ...) or -1 */
void    sched_worker_heartbeat(int32_t wid, const m_heartbeat_t *hb);
void    sched_worker_cache_inventory(int32_t wid, const m_cache_inv_t *inv);
void    sched_worker_cache_miss(int32_t wid, uint32_t job_id, const char *hash);
void    sched_worker_draining(int32_t wid);
void    sched_worker_conn_closed(int32_t wid);        /* EOF / error / after W_BYE */

/* job reports from workers */
void    sched_job_started(int32_t wid, uint32_t job_id, int32_t pid);
void    sched_job_done(int32_t wid, const m_job_done_t *done);
void    sched_job_checkpoint(int32_t wid, uint32_t job_id, const uint8_t *data, uint32_t len);

/* client requests (Track A has already parsed syntax and resolved -depends-on) */
typedef enum { SUBMIT_OK = 0, SUBMIT_QUEUE_FULL, SUBMIT_INVALID } submit_status_t;
/* spec->ndeps > 0 -> job is created WAITING, else QUEUED. Logs "Job N SUBMITTED by user". */
submit_status_t sched_submit(const job_spec_t *spec, const char *user,
                             uint32_t *job_id_out, char *err, size_t errlen);
/* return 0 = accepted, -1 = refused; msg receives the complete reply line(s) for the client */
int     sched_cancel(uint32_t job_id, const char *by_user, char *msg, size_t msglen);
int     sched_migrate(uint32_t job_id, const char *by_user, char *msg, size_t msglen);
/* dependency hooks used by Track A's deps.c (Section 8) */
int     sched_release_waiting(uint32_t job_id);                   /* WAITING -> QUEUED; -1 if not WAITING */
int     sched_cancel_waiting(uint32_t job_id, const char *why);   /* WAITING -> CANCELLED; -1 if not WAITING */

/* time: called by Track A every TICK_MS. Heartbeat timeouts + periodic pass. */
void    sched_tick(int64_t now);

/* read-only views for rendering (never modify through these pointers) */
job_t    *sched_job(uint32_t job_id);     /* NULL if unknown */
uint32_t  sched_max_job_id(void);         /* highest id assigned so far */
worker_t *sched_worker(int32_t wid);      /* NULL if unknown */
int       sched_worker_count(void);
worker_t *sched_worker_at(int idx);       /* 0 <= idx < count, ascending id */

/* =======================================================================
 * PART 2 — implemented by TRACK A (server.c, clients.c, transfer.c, logbuf.c,
 *          deps.c); called by TRACK B.
 * ======================================================================= */
/* Send to worker wid, in order: S_CKPT_PUT (if job->ckpt_len > 0), the binary
 * (if !job->is_bare && !worker_has_binary), then S_START_JOB. Also logs the
 * "sent ..." / "already cached ..." line (Section 13). */
void out_start_job(int32_t wid, const job_t *job, bool worker_has_binary);
void out_kill_job(int32_t wid, uint32_t job_id, kill_reason_t why);
void out_disconnect_worker(int32_t wid);   /* close connection (after DEAD) */
/* "[Event] <text>" to every session logged in as user */
void out_event(const char *user, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Called by B after EVERY job state change. A uses it for deps release/cascade (A7)
 * and to end logs -f follows of terminal jobs (A5). Must not call back into
 * sched_* functions that change the SAME job's state recursively without care. */
void out_job_state_changed(const job_t *job, job_state_t from, job_state_t to);

#endif /* OSN_SCHED_API_H */

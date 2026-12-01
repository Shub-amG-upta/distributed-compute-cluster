/* Per-job output ring buffers (spec §6: the scheduler keeps the last 64 KB of
 * every job's output) and live `logs -f` subscriptions. Track A, A2 + A5. */
#ifndef OSN_LOGBUF_H
#define OSN_LOGBUF_H
#include <stddef.h>
#include <stdint.h>
#include "types.h"

/* Store output bytes for a job and forward them to every follower of that job.
 * Appending more than the free space overwrites the oldest bytes; appending
 * more than LOGBUF_BYTES at once keeps only the last LOGBUF_BYTES. Job ids
 * outside 1..MAX_JOBS are ignored. */
void   logbuf_append(uint32_t job_id, const uint8_t *data, uint32_t len);

/* Bytes currently stored for the job (0 if none). */
size_t logbuf_size(uint32_t job_id);

/* The ring's content as at most two contiguous segments, oldest first:
 * the bytes are p1[0..n1) followed by p2[0..n2). Unused segments are NULL/0.
 * Pointers are valid until the next logbuf_append for that job. */
void   logbuf_segments(uint32_t job_id, const uint8_t **p1, size_t *n1,
                       const uint8_t **p2, size_t *n2);

/* ---- live following (A5) ---- */

/* From now on, send this job's new output to conn_id as S_LOG_DATA. */
void   logbuf_subscribe(int conn_id, uint32_t job_id);

/* Stop following and send S_LOG_END{job_id, footer}. No-op if not subscribed. */
void   logbuf_unsubscribe(int conn_id, uint32_t job_id, const char *footer);

/* The connection is gone: forget its subscriptions (nothing is sent). */
void   logbuf_drop_conn(int conn_id);

/* Number of (connection, job) follows: for tests and debugging. */
int    logbuf_follower_count(uint32_t job_id);

/* Called (through out_job_state_changed) after every job state change:
 * ends follows of jobs that became terminal, and marks a run boundary in the
 * ring when a job leaves its worker without finishing. */
void   logbuf_on_job_state(const job_t *job, job_state_t from, job_state_t to);

/* Above this much unsent output for one follower, stop sending it log data... */
#define LOGBUF_SKIP_ABOVE   (1024u * 1024u)
/* ...and resume (with a notice) once it has drained below this. */
#define LOGBUF_RESUME_BELOW (256u * 1024u)

#endif /* OSN_LOGBUF_H */

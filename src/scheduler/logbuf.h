/* Per-job output ring buffers (spec §6: the scheduler keeps the last 64 KB of
 * every job's output). Track A, A2; follow subscriptions arrive in A5. */
#ifndef OSN_LOGBUF_H
#define OSN_LOGBUF_H
#include <stddef.h>
#include <stdint.h>
#include "types.h"

/* Store output bytes for a job. Appending more than the free space overwrites
 * the oldest bytes; appending more than LOGBUF_BYTES at once keeps only the
 * last LOGBUF_BYTES. Job ids outside 1..MAX_JOBS are ignored. */
void   logbuf_append(uint32_t job_id, const uint8_t *data, uint32_t len);

/* Bytes currently stored for the job (0 if none). */
size_t logbuf_size(uint32_t job_id);

/* The ring's content as at most two contiguous segments, oldest first:
 * the bytes are p1[0..n1) followed by p2[0..n2). Unused segments are NULL/0.
 * Pointers are valid until the next logbuf_append for that job. */
void   logbuf_segments(uint32_t job_id, const uint8_t **p1, size_t *n1,
                       const uint8_t **p2, size_t *n2);

/* Called (through out_job_state_changed) after every job state change.
 * Empty for now; A5 ends `logs -f` follows here. */
void   logbuf_on_job_state(const job_t *job, job_state_t from, job_state_t to);

#endif /* OSN_LOGBUF_H */

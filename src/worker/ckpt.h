/* Checkpoints, worker side (spec §14).
 *
 * Cooperative checkpointing: the JOB saves its own small state file
 * ($OSN_CHECKPOINT_DIR/state, replaced atomically with rename), and the platform
 * only moves that file around:
 *   - before a job (re)starts anywhere, the scheduler sends S_CKPT_PUT; the worker
 *     places it in the job's checkpoint/ dir before exec (sandbox.c);
 *   - while it runs, the worker notices every new version (inode/size/mtime) and
 *     sends it as W_CHECKPOINT;
 *   - when it ends, one last look happens BEFORE W_JOB_DONE (job_finish), so a
 *     checkpoint saved on migrate's SIGTERM reaches the scheduler first. */
#ifndef OSN_CKPT_H
#define OSN_CKPT_H
#include <stdbool.h>
#include <stdint.h>
#include "protocol.h"
#include "wjobs.h"

#define CKPT_PENDING_TTL_MS 30000   /* a placed checkpoint whose START never comes */

typedef int (*ckpt_send_fn)(uint16_t type, const void *msg);
void ckpt_init(ckpt_send_fn send);  /* main.c: wconn_send; tests: a recorder */

/* S_CKPT_PUT: keep a copy until the matching S_START_JOB arrives. */
void ckpt_on_put(const m_ckpt_put_t *m);

/* jobs_on_start: move the pending checkpoint for job_id (if any) into
 * *data (malloc'd, caller owns) / *len. Returns true if there was one. */
bool ckpt_take(uint32_t job_id, uint8_t **data, uint32_t *len);

/* Drop pending checkpoints older than CKPT_PENDING_TTL_MS (monitor_tick), or all
 * of them (connection lost: a new identity gets fresh assignments). */
void ckpt_expire(int64_t now);
void ckpt_clear_pending(void);

/* Send checkpoint/state if it changed since the last one sent (or placed).
 * final = true: the last look, from job_finish, after the final output and
 * BEFORE W_JOB_DONE. */
void ckpt_poll(wjob_t *w, bool final);

#endif

/* Checkpoints, worker side (spec §14). C7 implements it. */
#ifndef OSN_CKPT_H
#define OSN_CKPT_H
#include <stdbool.h>
#include "wjobs.h"

/* C7: send checkpoint/state if it changed. final = true is the last look, from
 * job_finish, after the final output and BEFORE W_JOB_DONE. */
void ckpt_poll(wjob_t *w, bool final);

#endif

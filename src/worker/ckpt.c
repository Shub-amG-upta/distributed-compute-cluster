/* Checkpoints. C3: stub so monitor.c and job_finish can call it now; C7 fills it in. */
#include "ckpt.h"

void ckpt_poll(wjob_t *w, bool final)
{
    /* STUB: C7 (stat checkpoint/state, compare inode/size/mtime, send W_CHECKPOINT) */
    (void)w;
    (void)final;
}

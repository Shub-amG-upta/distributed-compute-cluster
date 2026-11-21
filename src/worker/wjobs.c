/* Fixed-size job table. A worker holds at most MAX_JOBS_PER_WORKER jobs (the
 * scheduler never sends more, because each job needs at least one core and a
 * worker has far fewer cores). A plain array keeps it simple: no malloc on the
 * hot path, and lookups over 64 entries are effectively free. */
#include <stdlib.h>
#include <string.h>
#include "wjobs.h"

static wjob_t g_jobs[MAX_JOBS_PER_WORKER];

static void wjob_reset(wjob_t *w)
{
    memset(w, 0, sizeof *w);
    w->pid = -1;
    w->out_fd = -1;
    w->err_pipe = -1;
    w->setup_stage = -1;
    w->phase = WJ_FREE;
}

wjob_t *wjob_alloc(uint32_t job_id)
{
    if (wjob_find(job_id) != NULL)
        return NULL;                    /* duplicate: never run the same job twice here */
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++) {
        if (!g_jobs[i].used) {
            wjob_reset(&g_jobs[i]);
            g_jobs[i].used = true;
            g_jobs[i].job_id = job_id;
            return &g_jobs[i];
        }
    }
    return NULL;                        /* table full */
}

wjob_t *wjob_find(uint32_t job_id)
{
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++)
        if (g_jobs[i].used && g_jobs[i].job_id == job_id)
            return &g_jobs[i];
    return NULL;
}

wjob_t *wjob_find_pid(pid_t pid)
{
    if (pid <= 0)
        return NULL;
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++)
        if (g_jobs[i].used && g_jobs[i].pid == pid)
            return &g_jobs[i];
    return NULL;
}

void wjob_free(wjob_t *w)
{
    if (w == NULL || !w->used)
        return;
    free(w->pending_ckpt);
    wjob_reset(w);                      /* used = false */
}

int wjob_count_active(void)
{
    int n = 0;
    for (int i = 0; i < MAX_JOBS_PER_WORKER; i++)
        if (g_jobs[i].used)
            n++;
    return n;
}

wjob_t *wjob_next(int *it)
{
    while (*it < MAX_JOBS_PER_WORKER) {
        wjob_t *w = &g_jobs[(*it)++];   /* advance first, so freeing w is safe */
        if (w->used)
            return w;
    }
    return NULL;
}

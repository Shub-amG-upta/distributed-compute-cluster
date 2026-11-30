/* fault.c — heartbeat timeouts, rescue, draining.
 * B1 PLACEHOLDER: replaced in B4. */
#include "fault.h"
#include "core.h"

void fault_check(int64_t now)
{
    /* PLACEHOLDER: replaced in B4 (SUSPECTED / DEAD from missed heartbeats) */
}

void fault_on_heartbeat(worker_t *w)
{
    /* PLACEHOLDER: replaced in B4 (SUSPECTED -> ALIVE) */
}

void fault_rescue_worker(worker_t *w)
{
    /* PLACEHOLDER: replaced in B4 (RUNNING -> LOST -> QUEUED / FAILED_PERMANENT) */
}

void sched_worker_draining(int32_t wid)
{
    /* PLACEHOLDER: replaced in B4 (events to job owners) */
    worker_t *w = sched_worker(wid);
    if (w != NULL && (w->state == W_ALIVE || w->state == W_SUSPECTED))
        core_worker_set_state(w, W_DRAINING, "drain requested on worker");
}

void sched_worker_conn_closed(int32_t wid)
{
    /* PLACEHOLDER: replaced in B4 (DRAINING with 0 jobs -> GONE) */
    worker_t *w = sched_worker(wid);
    if (w != NULL)
        w->conn_open = false;   /* no new jobs; SUSPECTED/DEAD still come from heartbeats */
}

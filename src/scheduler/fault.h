/* fault.h — heartbeat timeouts, rescue of jobs from DEAD workers, draining (B4). */
#ifndef OSN_FAULT_H
#define OSN_FAULT_H
#include <stdint.h>
#include "sched_api.h"

void fault_check(int64_t now);          /* start of every sched_tick */
void fault_on_heartbeat(worker_t *w);   /* after core.c updated last_hb_ms */
void fault_rescue_worker(worker_t *w);  /* re-queue / fail every job on a DEAD worker */

/* sched_worker_draining / sched_worker_conn_closed are defined in fault.c. */
#endif

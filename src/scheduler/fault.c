/* fault.c — failure detection from heartbeats, rescue of jobs from DEAD
 * workers with a retry limit (spec 4C), and the scheduler side of graceful
 * draining (spec 9).
 *
 * Over a network you cannot tell "dead" from "slow": all you have is time
 * since the last heartbeat. So:
 *   SUSPECTED (1 missed)  = stop giving it new work, but don't give up yet;
 *   DEAD      (3 missed)  = assume its jobs are gone and run them elsewhere.
 * A "dead" worker may in fact still be running the job (a partition), so a job
 * can run twice: at-least-once execution. The retry limit bounds that, and we
 * force-close the old connection so the worker notices and kills its jobs.
 */
#include <stdio.h>
#include <string.h>

#include "fault.h"
#include "core.h"
#include "pass.h"
#include "choose.h"
#include "control.h"
#include "preempt.h"
#include "names.h"
#include "log.h"
#include "util.h"

/* ======================================================================
 * Warnings to the owners of jobs on a worker (spec 3 "Events")
 * ====================================================================== */
typedef enum { WARN_SUSPECTED, WARN_DEAD, WARN_DRAINING } warn_t;

static void warn_owners(const worker_t *w, warn_t kind)
{
    char users[MAX_JOBS_PER_WORKER][USERNAME_MAX];
    int n = core_users_of_worker(w, users, MAX_JOBS_PER_WORKER);
    /* Each user once, even if they have several jobs there. Literal format
     * strings per case so the compiler can check them. */
    for (int i = 0; i < n; i++) {
        switch (kind) {
        case WARN_SUSPECTED:
            out_event(users[i], "WARNING: Worker %d SUSPECTED (missed heartbeat).", w->id);
            break;
        case WARN_DEAD:
            out_event(users[i], "WARNING: Worker %d DEAD.", w->id);
            break;
        case WARN_DRAINING:
            out_event(users[i], "Worker %d is DRAINING; your job will finish there.", w->id);
            break;
        }
    }
}

/* ======================================================================
 * Rescue
 * ====================================================================== */
void fault_rescue_worker(worker_t *w)
{
    if (w == NULL)
        return;

    /* Copy the id list first: core_worker_remove_job() shifts w->jobs while
     * we iterate, which would make us skip entries. */
    uint32_t ids[MAX_JOBS_PER_WORKER];
    uint32_t n = w->njobs;
    memcpy(ids, w->jobs, (size_t)n * sizeof ids[0]);

    for (uint32_t i = 0; i < n; i++) {
        job_t *j = sched_job(ids[i]);
        if (j == NULL)
            continue;
        core_worker_remove_job(w, j);
        j->worker_id = -1;
        j->pid = -1;

        /* (a) Already final: e.g. CANCELLED while its kill was in flight.
         * The worker is gone, so the kill is effectively done. */
        if (job_state_is_terminal(j->state)) {
            j->kill_pending = false;
            continue;
        }

        /* (b) A kill whose intent was "re-queue without using an attempt":
         * the machine dying doesn't change that intent. */
        if (j->kill_pending && j->kill_reason == KILL_MIGRATE) {
            control_finish_migration(j, w, "worker died during migration");
            continue;
        }
        if (j->kill_pending && j->kill_reason == KILL_PREEMPT) {
            preempt_on_victim_done(j, w);   /* re-queues, keeps the hold */
            continue;
        }
        j->kill_pending = false;

        /* (c) A normal RUNNING job: RUNNING -> LOST -> QUEUED or
         * FAILED_PERMANENT. One combined log line, so CORE_NOLOG on both. */
        core_job_set_state(j, JOB_LOST, CORE_NOLOG, NULL);

        if (j->attempt >= MAX_ATTEMPTS) {
            snprintf(j->diagnosis, sizeof j->diagnosis, "Lost with Worker %d (attempt %u of %d)",
                     w->id, j->attempt, MAX_ATTEMPTS);
            core_job_set_state(j, JOB_FAILED_PERMANENT, CORE_NOLOG, NULL);
            log_line("Job %u RUNNING -> LOST -> FAILED_PERMANENT", j->id);
            out_event(j->user, "Job %u FAILED_PERMANENT (lost %u times; retry limit reached).",
                      j->id, j->attempt);
        } else {
            /* The event names the attempt that was LOST (spec 4C example:
             * "(attempt 1) moved back to QUEUED", then "(attempt 2) RUNNING"). */
            uint32_t lost = j->attempt;
            j->attempt++;
            /* FORCE: an accepted job is never dropped, even above 1024 (4A). */
            core_job_set_state(j, JOB_QUEUED, CORE_NOLOG | CORE_FORCE_QUEUE, NULL);
            log_line("Job %u RUNNING -> LOST -> QUEUED", j->id);
            out_event(j->user, "Job %u (attempt %u) moved back to QUEUED.", j->id, lost);
        }
    }
    pass_request();
}

/* ======================================================================
 * Timeouts
 * ====================================================================== */
static void declare_dead(worker_t *w, uint32_t missed)
{
    char reason[64];
    snprintf(reason, sizeof reason, "%u missed heartbeats", missed);
    core_worker_set_state(w, W_DEAD, reason);
    warn_owners(w, WARN_DEAD);             /* before rescue empties the job list */

    /* Force-close the connection (decision 7). If the worker was only slow or
     * partitioned, it sees the disconnect, kills its jobs and re-registers as
     * a NEW worker; any late report from it about these jobs is ignored. */
    if (w->conn_open) {
        out_disconnect_worker(w->id);
        w->conn_open = false;
    }
    worker_clear_hashes(w);                /* never used again: free the memory */
    w->cpu_load = 0;                       /* last heartbeat's figure is meaningless now
                                            * (otherwise `nodes` shows a stale CPU %) */
    fault_rescue_worker(w);
}

void fault_check(int64_t now)
{
    int nw = sched_worker_count();
    for (int i = 0; i < nw; i++) {
        worker_t *w = sched_worker_at(i);
        if (w == NULL)
            continue;
        if (w->state != W_ALIVE && w->state != W_SUSPECTED && w->state != W_DRAINING)
            continue;

        /* Decision 8. Heartbeats are 2 s apart, but timers and the network
         * jitter. Checking at exactly 2.000 s would flap between ALIVE and
         * SUSPECTED on normal delays, so subtract a 500 ms grace first:
         *   missed = (elapsed - 500) / 2000  ->  SUSPECTED ~2.5 s, DEAD ~6.5 s. */
        int64_t elapsed = now - w->last_hb_ms;
        uint32_t missed = 0;
        if (elapsed > HB_GRACE_MS)
            missed = (uint32_t)((elapsed - HB_GRACE_MS) / HEARTBEAT_MS);
        w->missed = missed;

        /* Two independent checks, SUSPECTED first. If one tick sees several
         * misses at once (a delayed tick, a laptop waking from sleep), the
         * worker still goes ALIVE -> SUSPECTED -> DEAD and owners get both
         * warnings in the spec's order. Normal ticks behave as before. */
        if (w->state == W_ALIVE && missed >= MISSED_TO_SUSPECT) {
            core_worker_set_state(w, W_SUSPECTED,
                                  missed == 1 ? "1 missed heartbeat" : "missed heartbeats");
            warn_owners(w, WARN_SUSPECTED);
        }
        if (missed >= MISSED_TO_DEAD) {
            /* Also for DRAINING: going silent while draining is a real
             * failure, so its jobs are rescued. */
            declare_dead(w, missed);
        }
    }
}

void fault_on_heartbeat(worker_t *w)
{
    /* core.c has already refreshed last_hb_ms and ignored DEAD/GONE workers. */
    if (w != NULL && w->state == W_SUSPECTED)
        core_worker_set_state(w, W_ALIVE, "heartbeat received");
}

/* ======================================================================
 * Draining (spec 9) and connection loss (decision 6)
 * ====================================================================== */
void sched_worker_draining(int32_t wid)
{
    worker_t *w = sched_worker(wid);
    if (w == NULL || (w->state != W_ALIVE && w->state != W_SUSPECTED))
        return;   /* already draining, dead or gone: nothing to do */
    /* pass.c only matches ALIVE workers, so DRAINING gets no new jobs. */
    core_worker_set_state(w, W_DRAINING, "drain requested on worker");
    warn_owners(w, WARN_DRAINING);
}

void sched_worker_conn_closed(int32_t wid)
{
    worker_t *w = sched_worker(wid);
    if (w == NULL)
        return;
    w->conn_open = false;   /* can't send it anything: no new jobs */

    if (w->state == W_DRAINING && w->njobs == 0) {
        /* Spec 9: finished its jobs and left. Not a failure: nothing to rescue. */
        core_worker_set_state(w, W_GONE, "drained and disconnected");
    } else if (w->state == W_ALIVE || w->state == W_SUSPECTED || w->state == W_DRAINING) {
        /* Decision 6: let the heartbeat timer drive SUSPECTED -> DEAD, which
         * gives exactly the spec's event sequence. */
        log_line("Worker %d connection closed; waiting for heartbeat timeout", wid);
    }
    /* DEAD / GONE: we closed it ourselves, or it already left. */
}

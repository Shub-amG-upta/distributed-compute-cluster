/* Graceful draining (spec §9).
 *
 * Drain = stop ACCEPTING work (tell the scheduler with W_DRAIN; it marks us
 * DRAINING and assigns nothing new), FINISH the jobs already running, deliver
 * their final reports, then leave cleanly with W_BYE{BYE_DRAINED}. Nothing is
 * lost, so the scheduler rescues nothing: the worker goes DRAINING -> GONE.
 * A crash is the opposite: the scheduler only notices silence (missed
 * heartbeats) and must re-queue whatever was running there.
 *
 * Both triggers ("drain" on stdin and Ctrl+C) end up here from the poll()
 * loop: the SIGINT handler only writes a byte into the self-pipe, so this code
 * never runs inside a signal handler and may log, send and exit freely.
 */
#include <stdlib.h>

#include "drain.h"
#include "log.h"
#include "msg.h"
#include "wconn.h"
#include "wjobs.h"

#define BYE_FLUSH_MS 1000

static bool g_draining = false;

bool drain_active(void)
{
    return g_draining;
}

void drain_request(void)
{
    if (g_draining) {
        log_line("Already draining (%d active jobs).", wjob_count_active());
        return;
    }
    if (!wconn_connected()) {
        /* Between connections (we are retrying): our jobs were already killed
         * when the connection dropped, so there is nothing left to finish. */
        log_line("Drain requested while not connected (%d active jobs). Exiting.", wjob_count_active());
        exit(0);
    }
    g_draining = true;
    log_line("Draining initiated locally.");
    wconn_send(MSG_W_DRAIN, NULL);       /* empty payload */
    drain_check();                       /* no jobs at all => done right away */
}

void drain_check(void)
{
    if (!g_draining || !wconn_connected() || wjob_count_active() > 0)
        return;
    /* Every W_JOB_DONE must have LEFT the tx buffer before W_BYE: the scheduler
     * treats W_BYE / EOF as "this worker is gone", so a report still sitting in
     * our buffer when we exit would be lost and the job would look abandoned. */
    if (conn_pending(wconn_conn()) > 0)
        return;                          /* the loop flushes it; we come back next iteration */
    log_line("Drain complete (0 active jobs). Exiting gracefully.");
    m_bye_t bye = { .reason = BYE_DRAINED };
    wconn_send(MSG_W_BYE, &bye);
    wconn_flush_blocking(BYE_FLUSH_MS);  /* short blocking wait: we exit right after */
    wconn_close();
    exit(0);
}

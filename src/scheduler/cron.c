/*
 * cron.c — `submit ... -every S` templates (Track A, A7; spec §12).
 *
 * A template is not a job. Every S seconds it injects a COPY through the
 * normal sched_submit(): a real job with a new id, which can hit QUEUE_FULL
 * like any other submit, and which runs even if the previous copy is still
 * running (spec §12: copies are independent).
 *
 * NO DRIFT. The next run is scheduled with next_due += period, not
 * now + period. Ticks arrive a little late (the loop wakes every 100 ms, and
 * may be busy), and with now + period each run would inherit the previous
 * run's lateness, so the schedule would slowly slide. With += the error never
 * accumulates: run k is due at start + k * period.
 * Times come from the monotonic clock (now_ms): wall-clock time can jump
 * (NTP, the user changing the clock) and would fire runs early or late.
 */
#include "cron.h"

#include <stdio.h>
#include <string.h>

#include "deps.h"
#include "log.h"
#include "sched_api.h"
#include "util.h"

static cron_t g_crons[MAX_CRONS];
static int    g_ncrons;

static cron_t *cron_find(uint32_t id)
{
    for (int i = 0; i < g_ncrons; i++)
        if (g_crons[i].id == id)
            return &g_crons[i];
    return NULL;
}

int cron_count(void) { return g_ncrons; }
const cron_t *cron_at(int idx) { return (idx >= 0 && idx < g_ncrons) ? &g_crons[idx] : NULL; }

int cron_register(const job_spec_t *spec, const char *user, uint32_t *id_out, char *err, size_t errlen)
{
    if (g_ncrons == MAX_CRONS) {
        snprintf(err, errlen, "too many cron templates (at most %d).", MAX_CRONS);
        return -1;
    }
    cron_t *c = &g_crons[g_ncrons];
    memset(c, 0, sizeof *c);
    c->used = true;
    c->id = FIRST_CRON_ID + (uint32_t)g_ncrons;
    strlcpy_osn(c->user, user, sizeof c->user);
    c->spec = *spec;
    c->every_s = spec->every_s;
    c->next_due_ms = now_ms();          /* first run: now (cron_inject_now) */
    g_ncrons++;
    *id_out = c->id;
    log_line("Cron %u registered by %s: every %us", c->id, user, c->every_s);
    return 0;
}

/* Inject run number c->due + 1 through the normal submit path. */
static void inject(cron_t *c)
{
    job_spec_t s = c->spec;
    c->due++;
    s.every_s = 0;                      /* the copy is a normal job */
    s.ndeps = 0;
    s.cron_id = c->id;
    s.cron_run = c->due;

    uint32_t jid = 0;
    char err[256] = "";
    submit_status_t rc = sched_submit(&s, c->user, &jid, err, sizeof err);
    if (rc == SUBMIT_OK) {
        c->runs++;
        deps_note_job(sched_job(jid));  /* copies with -group join the group */
        log_line("Cron %u injected Job %u (run #%u)", c->id, jid, c->due);
        out_event(c->user, "Cron %u injected Job %u (run #%u).", c->id, jid, c->due);
    } else if (rc == SUBMIT_QUEUE_FULL) {
        /* decision 4: a cron copy that hits the 1024 cap is skipped, not queued */
        log_line("Cron %u skipped run #%u: queue full", c->id, c->due);
        out_event(c->user, "Cron %u skipped run #%u: queue full.", c->id, c->due);
    } else {
        log_line("Cron %u skipped run #%u: %s", c->id, c->due, err[0] ? err : "rejected");
        out_event(c->user, "Cron %u skipped run #%u: %s.", c->id, c->due, err[0] ? err : "rejected");
    }
}

void cron_inject_now(uint32_t id)
{
    cron_t *c = cron_find(id);
    if (!c || c->cancelled)
        return;
    inject(c);
    c->next_due_ms = now_ms() + (int64_t)c->every_s * 1000;
}

void cron_tick(int64_t now)
{
    for (int i = 0; i < g_ncrons; i++) {
        cron_t *c = &g_crons[i];
        if (c->cancelled)
            continue;
        int64_t period = (int64_t)c->every_s * 1000;
        int n = 0;
        while (now >= c->next_due_ms && n < CRON_MAX_CATCHUP) {
            inject(c);
            c->next_due_ms += period;   /* "+= period": lateness does not accumulate */
            n++;
        }
        /* Far behind (the machine was suspended): do not fire a burst of
         * missed runs; continue the schedule from now. */
        if (now >= c->next_due_ms)
            c->next_due_ms = now + period;
    }
}

int cron_cancel(uint32_t id, char *msg, size_t msglen)
{
    cron_t *c = cron_find(id);
    if (!c) {
        snprintf(msg, msglen, "[Client] Error: no such cron template %u.\n", id);
        return -1;
    }
    if (c->cancelled) {
        snprintf(msg, msglen, "[Client] Error: cron template %u is already cancelled.\n", id);
        return -1;
    }
    c->cancelled = true;                /* copies already queued/running are untouched */
    log_line("Cron %u cancelled after %u run(s)", id, c->runs);
    snprintf(msg, msglen,
             "[Client] Cron template %u cancelled after %u run(s); existing jobs are not affected.\n",
             id, c->runs);
    return 0;
}

/* Unit test for src/scheduler/cron.c (A7), with tests/stubs/sched_stub.c.
 * cron_tick() takes the time as an argument, so drift and catch-up are tested
 * exactly, without sleeping. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "check.h"
#include "cron.h"
#include "deps.h"
#include "sched_api.h"

static char g_events[2048][160];
static int  g_nev;
void out_event(const char *user, const char *fmt, ...)
{
    char text[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (g_nev < 2048)
        snprintf(g_events[g_nev++], sizeof g_events[0], "%s: %s", user, text);
}
void out_job_state_changed(const job_t *job, job_state_t from, job_state_t to) { deps_on_job_state(job, from, to); }
void out_start_job(int32_t wid, const job_t *job, bool has) { (void)wid; (void)job; (void)has; }
void out_kill_job(int32_t wid, uint32_t id, kill_reason_t why) { (void)wid; (void)id; (void)why; }
void out_disconnect_worker(int32_t wid) { (void)wid; }

static bool has_event(const char *text)
{
    for (int i = 0; i < g_nev; i++)
        if (strstr(g_events[i], text))
            return true;
    return false;
}
static int count_events(const char *text)
{
    int n = 0;
    for (int i = 0; i < g_nev; i++)
        n += strstr(g_events[i], text) != NULL;
    return n;
}

int main(void)
{
    sched_init(ALGO_FIFO);                /* no workers: every job stays QUEUED */

    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    strcpy(sp.path, "hello");
    sp.cores = 1; sp.ram_mb = 1; sp.time_s = 5; sp.prio = 2; sp.group = 4;
    sp.every_s = 10;                      /* period 10 000 ms */
    char err[256], msg[256];
    uint32_t id = 0;

    CHECK_EQ_INT(cron_count(), 0);
    CHECK_EQ_INT(cron_register(&sp, "kg", &id, err, sizeof err), 0);
    CHECK_EQ_INT(id, FIRST_CRON_ID);
    CHECK_EQ_INT(sched_max_job_id(), 0);  /* registering does not inject */

    /* first run: right away */
    cron_inject_now(id);
    const cron_t *c = cron_at(0);
    CHECK_EQ_INT(c->runs, 1);
    const job_t *j1 = sched_job(1);
    CHECK(j1 != NULL);
    CHECK_EQ_INT(j1->cron_id, id);
    CHECK_EQ_INT(j1->cron_run, 1);
    CHECK_EQ_INT(j1->spec.every_s, 0);    /* the copy is a normal job */
    CHECK_EQ_STR(j1->user, "kg");
    CHECK(has_event("kg: Cron 1 injected Job 1 (run #1)."));

    /* nothing before the period has elapsed */
    int64_t base = c->next_due_ms;
    cron_tick(base - 1);
    CHECK_EQ_INT(c->runs, 1);

    /* a late tick (+70 ms) injects run 2, and run 3 is due at base + 2 periods,
     * NOT at (base + 70) + period: no drift */
    cron_tick(base + 70);
    CHECK_EQ_INT(c->runs, 2);
    CHECK_EQ_INT(sched_job(2)->cron_run, 2);
    CHECK(c->next_due_ms == base + 10000);
    cron_tick(base + 10000 + 95);
    CHECK_EQ_INT(c->runs, 3);
    CHECK(c->next_due_ms == base + 20000);
    CHECK(has_event("kg: Cron 1 injected Job 3 (run #3)."));

    /* far behind (suspended laptop): at most 3 catch-up runs, then resync to now */
    int64_t later = base + 20000 + 10 * 10000;
    cron_tick(later);
    CHECK_EQ_INT(c->runs, 3 + CRON_MAX_CATCHUP);
    CHECK(c->next_due_ms == later + 10000);

    /* copies with -group 4 join group 4 (deps_note_job) */
    job_spec_t dsp;
    memset(&dsp, 0, sizeof dsp);
    CHECK_EQ_INT(deps_resolve("g4", &dsp, err, sizeof err), 0);
    CHECK_EQ_INT(dsp.ndeps, (int)c->runs);

    /* queue full: the copy is skipped with an event, not queued */
    while (sched_submit(&(job_spec_t){ .path = "x", .cores = 1, .ram_mb = 1, .time_s = 1, .prio = 1 },
                        "filler", &(uint32_t){0}, err, sizeof err) == SUBMIT_OK)
        ;
    uint32_t before = sched_max_job_id();
    cron_tick(c->next_due_ms);
    CHECK_EQ_INT(sched_max_job_id(), before);
    CHECK(has_event("kg: Cron 1 skipped run #7: queue full."));
    CHECK_EQ_INT(c->runs, 6);             /* skipped runs are not counted as runs... */
    CHECK_EQ_INT(c->due, 7);              /* ...but they do use up a run number */

    /* cancel: no more injections; a second cancel and an unknown id are errors */
    CHECK_EQ_INT(cron_cancel(id, msg, sizeof msg), 0);
    CHECK_EQ_STR(msg, "[Client] Cron template 1 cancelled after 6 run(s); existing jobs are not affected.\n");
    int ev = count_events("Cron 1 ");
    cron_tick(c->next_due_ms + 100000);
    cron_inject_now(id);
    CHECK_EQ_INT(count_events("Cron 1 "), ev);
    CHECK_EQ_INT(cron_cancel(id, msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: cron template 1 is already cancelled.\n");
    CHECK_EQ_INT(cron_cancel(99, msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: no such cron template 99.\n");
    CHECK_EQ_INT(sched_job(1)->state, JOB_QUEUED);   /* existing copies untouched */

    /* a second template gets the next id */
    uint32_t id2 = 0;
    CHECK_EQ_INT(cron_register(&sp, "mdot", &id2, err, sizeof err), 0);
    CHECK_EQ_INT(id2, FIRST_CRON_ID + 1);
    CHECK_EQ_INT(cron_count(), 2);

    return CHECK_SUMMARY();
}

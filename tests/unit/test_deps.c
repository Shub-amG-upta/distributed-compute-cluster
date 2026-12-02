/* Unit test for src/scheduler/deps.c (A7), linked with tests/stubs/sched_stub.c
 * so jobs really move WAITING -> QUEUED -> RUNNING -> COMPLETED/FAILED. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "check.h"
#include "deps.h"
#include "sched_api.h"

/* ---- Part 2 of sched_api.h, faked: events are recorded ---- */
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
void out_job_state_changed(const job_t *job, job_state_t from, job_state_t to)
{
    deps_on_job_state(job, from, to);     /* what logbuf.c does in the real scheduler */
}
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

static int32_t g_wid;

/* submit a job (optionally with a -depends-on text and a group) */
static uint32_t submit(const char *user, const char *deps, uint32_t group)
{
    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    strcpy(sp.path, "hello");
    sp.cores = 1; sp.ram_mb = 1; sp.time_s = 10; sp.prio = 2;
    sp.group = group;
    char err[256];
    if (deps && deps_resolve(deps, &sp, err, sizeof err) != 0) {
        fprintf(stderr, "resolve failed: %s\n", err);
        return 0;
    }
    uint32_t id = 0;
    CHECK_EQ_INT(sched_submit(&sp, user, &id, err, sizeof err), SUBMIT_OK);
    deps_note_job(sched_job(id));
    deps_after_submit(id);
    deps_drain();                         /* what the event loop does after each request */
    return id;
}

static job_state_t st(uint32_t id) { return sched_job(id)->state; }

/* run every QUEUED job onto the worker, then finish job `id` */
static void finish(uint32_t id, int result)
{
    sched_tick(0);
    CHECK_EQ_INT(st(id), JOB_RUNNING);
    m_job_done_t d;
    memset(&d, 0, sizeof d);
    d.job_id = id;
    d.result = (uint8_t)result;
    d.end_reason = END_EXITED;
    d.exit_code = result == RESULT_COMPLETED ? 0 : 1;
    if (result != RESULT_COMPLETED)
        strcpy(d.diagnosis, "Exited with code 1");
    sched_job_done(g_wid, &d);
    deps_drain();                         /* the event loop drains after each worker frame */
}

static int resolve_err(const char *text, char *err)
{
    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    return deps_resolve(text, &sp, err, 256);
}

int main(void)
{
    sched_init(ALGO_FIFO);
    m_register_t reg = { .cores = 64, .ram_mb = 65536, .gpus = 0 };
    strcpy(reg.hostname, "test");
    g_wid = sched_worker_register(1, &reg);

    /* jobs 1..6; 5 and 6 are in group 3 */
    uint32_t j1 = submit("lordz", NULL, 0), j2 = submit("lordz", NULL, 0);
    submit("lordz", NULL, 0); submit("lordz", NULL, 0);
    uint32_t j5 = submit("lordz", NULL, 3), j6 = submit("lordz", NULL, 3);
    CHECK_EQ_INT(j1, 1); CHECK_EQ_INT(j6, 6);

    /* ---- resolve: groups expand to current members, duplicates removed ---- */
    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    char err[256];
    CHECK_EQ_INT(deps_resolve("1,2,g3,5,1", &sp, err, sizeof err), 0);
    CHECK_EQ_INT(sp.ndeps, 4);
    CHECK(sp.deps[0] == 1 && sp.deps[1] == 2 && sp.deps[2] == 5 && sp.deps[3] == 6);

    /* ---- errors ---- */
    CHECK_EQ_INT(resolve_err("99", err), -1);       CHECK_EQ_STR(err, "unknown job 99.");
    CHECK_EQ_INT(resolve_err("1,g9", err), -1);     CHECK_EQ_STR(err, "unknown group g9.");
    CHECK_EQ_INT(resolve_err("g0", err), -1);       CHECK_EQ_STR(err, "unknown group g0.");
    const char *bad[] = { "", "1,,2", "1,", ",1", "x", "g", "1 2", "-1", "g3x", "12345678901234567890123456789012345" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK_EQ_INT(resolve_err(bad[i], err), -1);
        CHECK(strstr(err, "bad -depends-on list") != NULL);
    }
    /* too many: 65 distinct existing jobs */
    char cmsg[256];
    for (int i = 0; i < 60; i++)            /* fillers only need to exist: cancel them at once */
        CHECK_EQ_INT(sched_cancel(submit("filler", NULL, 0), "filler", cmsg, sizeof cmsg), 0);
    char many[1024] = "";
    for (int i = 1; i <= 65; i++)
        snprintf(many + strlen(many), sizeof many - strlen(many), "%s%d", i > 1 ? "," : "", i);
    CHECK_EQ_INT(resolve_err(many, err), -1);
    CHECK(strstr(err, "too many dependencies") != NULL);

    /* ---- W waits on 1,2,g3 = {1,2,5,6}; a later member of group 3 is not waited for ---- */
    uint32_t w = submit("kg", "1,2,g3", 0);
    CHECK_EQ_INT(st(w), JOB_WAITING);
    uint32_t late = submit("lordz", NULL, 3);            /* joins group 3 after W was submitted */
    finish(j1, RESULT_COMPLETED);
    finish(j2, RESULT_COMPLETED);
    finish(j5, RESULT_COMPLETED);
    CHECK_EQ_INT(st(w), JOB_WAITING);                     /* still waiting on 6 */
    finish(j6, RESULT_COMPLETED);
    CHECK_EQ_INT(st(w), JOB_QUEUED);                      /* released; `late` did not matter */
    CHECK(st(late) != JOB_COMPLETED);
    char want[128];
    snprintf(want, sizeof want, "kg: Job %u moved from WAITING to QUEUED (dependency satisfied).", w);
    CHECK(has_event(want));

    /* ---- chain a <- b <- c: a FAILED cancels b, and b's cancel cancels c ---- */
    uint32_t a = submit("lordz", NULL, 0);
    char dep[32];
    snprintf(dep, sizeof dep, "%u", a);
    uint32_t b = submit("kg", dep, 0);
    snprintf(dep, sizeof dep, "%u", b);
    uint32_t c = submit("mdot", dep, 0);
    finish(a, RESULT_FAILED);
    CHECK_EQ_INT(st(a), JOB_FAILED);
    CHECK_EQ_INT(st(b), JOB_CANCELLED);
    CHECK_EQ_INT(st(c), JOB_CANCELLED);
    snprintf(want, sizeof want, "kg: Job %u CANCELLED (dependency Job %u FAILED).", b, a);
    CHECK(has_event(want));
    snprintf(want, sizeof want, "mdot: Job %u CANCELLED (dependency Job %u CANCELLED).", c, b);
    CHECK(has_event(want));
    CHECK(strstr(sched_job(b)->diagnosis, "dependency Job") != NULL);
    snprintf(want, sizeof want, "dependency Job %u FAILED", a);
    CHECK(deps_cancel_reason(b) && strcmp(deps_cancel_reason(b), want) == 0);
    CHECK(deps_cancel_reason(a) == NULL);
    /* the cascade happens in deps_drain(), not inside the state-change callback */
    uint32_t q1 = submit("lordz", NULL, 0);
    snprintf(dep, sizeof dep, "%u", q1);
    uint32_t q2 = submit("lordz", dep, 0);
    CHECK_EQ_INT(sched_cancel(q1, "lordz", cmsg, sizeof cmsg), 0);
    CHECK_EQ_INT(st(q2), JOB_WAITING);    /* only recorded so far */
    deps_drain();
    CHECK_EQ_INT(st(q2), JOB_CANCELLED);

    /* ---- a long chain cascades through the worklist (no deep recursion) ---- */
    uint32_t head = submit("lordz", NULL, 0), prev = head, tail = 0;
    for (int i = 0; i < 40; i++) {
        snprintf(dep, sizeof dep, "%u", prev);
        prev = tail = submit("lordz", dep, 0);
    }
    CHECK_EQ_INT(sched_cancel(head, "lordz", cmsg, sizeof cmsg), 0);   /* QUEUED -> CANCELLED */
    deps_drain();
    CHECK_EQ_INT(st(tail), JOB_CANCELLED);

    /* ---- diamond top <- {l, r} <- bottom: released only after BOTH complete ---- */
    uint32_t top = submit("lordz", NULL, 0);
    snprintf(dep, sizeof dep, "%u", top);
    uint32_t l = submit("lordz", dep, 0), r = submit("lordz", dep, 0);
    snprintf(dep, sizeof dep, "%u,%u", l, r);
    uint32_t bottom = submit("lordz", dep, 0);
    finish(top, RESULT_COMPLETED);
    CHECK_EQ_INT(st(l), JOB_QUEUED);
    CHECK_EQ_INT(st(r), JOB_QUEUED);
    CHECK_EQ_INT(st(bottom), JOB_WAITING);
    finish(l, RESULT_COMPLETED);
    CHECK_EQ_INT(st(bottom), JOB_WAITING);
    finish(r, RESULT_COMPLETED);
    CHECK_EQ_INT(st(bottom), JOB_QUEUED);

    /* ---- immediate evaluation at submit ---- */
    snprintf(dep, sizeof dep, "%u", top);                 /* top is COMPLETED already */
    uint32_t now_ok = submit("lordz", dep, 0);
    CHECK_EQ_INT(st(now_ok), JOB_QUEUED);
    snprintf(dep, sizeof dep, "%u,%u", top, a);           /* a FAILED already */
    uint32_t now_bad = submit("kg", dep, 0);
    CHECK_EQ_INT(st(now_bad), JOB_CANCELLED);
    snprintf(want, sizeof want, "kg: Job %u CANCELLED (dependency Job %u FAILED).", now_bad, a);
    CHECK(has_event(want));

    return CHECK_SUMMARY();
}

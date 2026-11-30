/* test_pass.c — B2 unit tests: FIFO / PRIORITY / aging, matching, start and
 * finish handling, events and log lines. Fake clock + out_stub, no sockets. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "../stubs/out_stub.h"
#include "core.h"
#include "pass.h"
#include "names.h"
#include "log.h"
#include "util.h"

#define EQ(a, b) CHECK_EQ_INT((int)(a), (int)(b))

/* ---------- fake clock ---------- */
static int64_t t_now;
static int64_t fake_now(void) { return t_now; }

/* ---------- capture stdout (to check exact log lines) ---------- */
static char  t_cap[1 << 16];
static int   t_cap_saved = -1;
static FILE *t_cap_f;

static void capture_begin(void)
{
    fflush(stdout);
    t_cap_f = tmpfile();
    if (t_cap_f == NULL)
        return;
    t_cap_saved = dup(STDOUT_FILENO);
    dup2(fileno(t_cap_f), STDOUT_FILENO);
}

static const char *capture_end(void)
{
    t_cap[0] = '\0';
    if (t_cap_f == NULL)
        return t_cap;
    fflush(stdout);
    dup2(t_cap_saved, STDOUT_FILENO);
    close(t_cap_saved);
    rewind(t_cap_f);
    size_t n = fread(t_cap, 1, sizeof t_cap - 1, t_cap_f);
    t_cap[n] = '\0';
    fclose(t_cap_f);
    t_cap_f = NULL;
    fputs(t_cap, stdout);           /* still show it in the test log */
    return t_cap;
}

/* ---------- helpers ---------- */
static void reset(sched_algo_t algo)
{
    t_now = 0;
    sched_test_set_clock(fake_now);
    sched_init(algo);
    out_stub_reset();
}

/* Advance the clock and tick. Every live worker is treated as having just sent
 * a heartbeat, so B4's timeouts (SUSPECTED at ~2.5 s, DEAD at ~6.5 s) never
 * fire here: these tests are about scheduling, test_fault.c covers timeouts. */
static void tick(int64_t t)
{
    t_now = t;
    for (int i = 0; i < sched_worker_count(); i++) {
        worker_t *w = sched_worker_at(i);
        if (w->state != W_DEAD && w->state != W_GONE)
            w->last_hb_ms = t;
    }
    sched_tick(t);
}

static uint32_t submit_full(const char *user, const char *path, uint32_t cores,
                            uint32_t ram, uint32_t prio, uint32_t gpus)
{
    job_spec_t s;
    memset(&s, 0, sizeof s);
    strlcpy_osn(s.path, path, sizeof s.path);
    s.cores = cores;
    s.ram_mb = ram;
    s.time_s = 10;
    s.prio = prio;
    s.gpus = gpus;
    uint32_t id = 0;
    char err[256];
    return sched_submit(&s, user, &id, err, sizeof err) == SUBMIT_OK ? id : 0;
}

static uint32_t submit(const char *user, uint32_t cores, uint32_t prio)
{
    return submit_full(user, "/tmp/osn_testbin/hello", cores, 64, prio, 0);
}

static int32_t add_worker(uint32_t cores, uint32_t ram, uint32_t gpus)
{
    m_register_t r;
    memset(&r, 0, sizeof r);
    r.cores = cores;
    r.ram_mb = ram;
    r.gpus = gpus;
    strlcpy_osn(r.hostname, "testhost", sizeof r.hostname);
    return sched_worker_register(-1, &r);
}

static void done(int32_t wid, uint32_t job_id, job_result_t result, end_reason_t why,
                 int code, int sig, const char *diag)
{
    m_job_done_t d;
    memset(&d, 0, sizeof d);
    d.job_id = job_id;
    d.result = (uint8_t)result;
    d.end_reason = (uint8_t)why;
    d.exit_code = code;
    d.term_signal = sig;
    d.peak_rss_kb = 2048;
    d.cpu_ms = 1500;
    strlcpy_osn(d.diagnosis, diag, sizeof d.diagnosis);
    sched_job_done(wid, &d);
}

static job_state_t st(uint32_t id) { return sched_job(id)->state; }

/* ====================================================================== */

static void test_fifo_head_of_line(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));
    uint32_t big = submit("lordz", 4, 2);     /* oldest, cannot fit anywhere */
    uint32_t small = submit("lordz", 1, 2);   /* would fit, but FIFO must not skip */
    tick(0);
    EQ(out_stub_nstarts, 0);
    EQ(st(big), JOB_QUEUED);
    EQ(st(small), JOB_QUEUED);
    EQ(w->free_cores, 2);

    /* FIFO does keep going after a job that DID start. */
    reset(ALGO_FIFO);
    add_worker(2, 1024, 0);
    uint32_t a = submit("lordz", 1, 2);
    uint32_t b = submit("lordz", 1, 2);
    tick(0);
    EQ(out_stub_nstarts, 2);
    EQ(st(a), JOB_RUNNING);
    EQ(st(b), JOB_RUNNING);
    EQ(sched_job(a)->eff_prio, 2);            /* FIFO: no aging */
}

static void test_priority_skips(void)
{
    reset(ALGO_PRIORITY);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));
    uint32_t big = submit("lordz", 4, 2);
    uint32_t small = submit("lordz", 1, 2);
    tick(0);
    EQ(st(big), JOB_QUEUED);
    EQ(st(small), JOB_RUNNING);
    EQ(sched_job(small)->worker_id, w->id);
    EQ(out_stub_nstarts, 1);
    EQ(out_stub_starts[0].job_id, small);
}

static void test_priority_order(void)
{
    /* prio 1 beats an older prio 3. */
    reset(ALGO_PRIORITY);
    add_worker(1, 1024, 0);
    t_now = 0;
    uint32_t low = submit("lordz", 1, 3);
    t_now = 1;
    uint32_t high = submit("lordz", 1, 1);
    tick(1);
    EQ(st(high), JOB_RUNNING);
    EQ(st(low), JOB_QUEUED);

    /* Equal priority: older submission first. */
    reset(ALGO_PRIORITY);
    add_worker(1, 1024, 0);
    t_now = 0;
    uint32_t older = submit("lordz", 1, 2);
    t_now = 5;
    uint32_t newer = submit("lordz", 1, 2);
    tick(5);
    EQ(st(older), JOB_RUNNING);
    EQ(st(newer), JOB_QUEUED);
}

static void test_aging(void)
{
    reset(ALGO_PRIORITY);
    int32_t wid = add_worker(1, 1024, 0);
    uint32_t sat = submit("mdot", 1, 1);      /* occupies the only core */
    tick(0);
    EQ(st(sat), JOB_RUNNING);

    uint32_t a = submit("kaush", 1, 3);       /* queued at t = 0 */
    job_t *ja = sched_job(a);

    /* pass_request() before each tick: ticks 1 ms apart with no trigger
     * would (correctly) not run a pass. */
    pass_request(); tick(9999);  EQ(ja->eff_prio, 3);   /* 9.999 s: still 3 */
    pass_request(); tick(10000); EQ(ja->eff_prio, 2);   /* 10 s: 2 */
    pass_request(); tick(19999); EQ(ja->eff_prio, 2);
    pass_request(); tick(20000); EQ(ja->eff_prio, 1);   /* 20 s: 1 */
    pass_request(); tick(60000); EQ(ja->eff_prio, 1);   /* never better than 1 */

    /* A fresh prio-1 job ties with the aged job on eff_prio 1, so the OLDER one wins. */
    t_now = 60000;
    uint32_t b = submit("lordz", 1, 1);
    tick(60000);
    EQ(st(a), JOB_QUEUED);                    /* worker still full */
    done(wid, sat, RESULT_COMPLETED, END_EXITED, 0, 0, "exit code 0");
    tick(60001);
    EQ(st(a), JOB_RUNNING);
    EQ(st(b), JOB_QUEUED);
}

static void test_resources_and_gpus(void)
{
    reset(ALGO_PRIORITY);
    worker_t *w = sched_worker(add_worker(4, 2048, 0));
    uint32_t g = submit_full("lordz", "/x/train", 1, 64, 2, 1);  /* needs a GPU */
    uint32_t n = submit_full("lordz", "/x/hello", 2, 512, 2, 0);
    tick(0);
    EQ(st(g), JOB_QUEUED);                    /* never matches a 0-GPU worker */
    EQ(st(n), JOB_RUNNING);
    EQ(w->free_cores, 2);
    EQ(w->free_ram_mb, 1536);
    EQ(w->njobs, 1);

    done(w->id, n, RESULT_COMPLETED, END_EXITED, 0, 0, "exit code 0");
    EQ(w->free_cores, 4);
    EQ(w->free_ram_mb, 2048);
    EQ(w->njobs, 0);

    worker_t *gw = sched_worker(add_worker(2, 1024, 1));
    tick(1);
    EQ(st(g), JOB_RUNNING);
    EQ(sched_job(g)->worker_id, gw->id);
    EQ(gw->free_gpus, 0);
}

static void test_only_alive_connected(void)
{
    reset(ALGO_PRIORITY);
    worker_t *draining  = sched_worker(add_worker(4, 2048, 0));
    worker_t *suspected = sched_worker(add_worker(4, 2048, 0));
    worker_t *closed    = sched_worker(add_worker(4, 2048, 0));
    core_worker_set_state(draining, W_DRAINING, "test");
    core_worker_set_state(suspected, W_SUSPECTED, "test");
    closed->conn_open = false;

    uint32_t j = submit("lordz", 1, 2);
    tick(0);
    EQ(st(j), JOB_QUEUED);
    EQ(out_stub_nstarts, 0);

    core_worker_set_state(suspected, W_ALIVE, "test");
    pass_request();                           /* B4's heartbeat path requests one */
    tick(1);
    EQ(st(j), JOB_RUNNING);
    EQ(sched_job(j)->worker_id, suspected->id);
}

static void test_events_and_logs(void)
{
    reset(ALGO_FIFO);
    int32_t wid = add_worker(4, 2048, 0);
    uint32_t j1 = submit("lordz", 1, 2);

    capture_begin();
    tick(0);
    const char *log = capture_end();
    CHECK(strstr(log, "Job 1 -> Worker 1001 (only qualifying worker)") != NULL);
    CHECK(strstr(log, "Job 1 QUEUED -> RUNNING") != NULL);

    CHECK(out_stub_find_event("Job 1 RUNNING on Worker 1001.") >= 0);
    CHECK_EQ_STR(out_stub_events[out_stub_find_event("Job 1 RUNNING")].user, "lordz");
    EQ(out_stub_starts[0].wid, wid);
    EQ(out_stub_starts[0].job_id, j1);

    sched_job_started(wid, j1, 4242);
    EQ(sched_job(j1)->pid, 4242);

    done(wid, j1, RESULT_COMPLETED, END_EXITED, 0, 0, "exit code 0");
    EQ(st(j1), JOB_COMPLETED);
    EQ(sched_job(j1)->pid, -1);
    EQ(sched_job(j1)->tel.peak_rss_kb, 2048);
    EQ(sched_job(j1)->tel.cpu_ms, 1500);
    CHECK(out_stub_find_event("Job 1 COMPLETED successfully.") >= 0);

    uint32_t j2 = submit("mdot", 1, 2);
    tick(1);
    capture_begin();
    /* The worker's text ends with "."; we must not print "..". */
    done(wid, j2, RESULT_FAILED, END_SIGNALED, 0, 11,
         "Terminated by signal 11 (SIGSEGV - Segmentation Fault).");
    log = capture_end();
    EQ(st(j2), JOB_FAILED);
    CHECK(strstr(log, "[ERROR] Job 2 Failed. Diagnosis: Terminated by signal 11 "
                      "(SIGSEGV - Segmentation Fault).") != NULL);
    CHECK(strstr(log, "..") == NULL);
    int e = out_stub_find_event("Job 2 FAILED. Reason: Terminated by signal 11 "
                                "(SIGSEGV - Segmentation Fault).");
    CHECK(e >= 0);
    if (e >= 0)
        CHECK_EQ_STR(out_stub_events[e].user, "mdot");   /* only the owner */
    EQ(sched_job(j2)->term_signal, 11);
    EQ(sched_job(j2)->end_reason, END_SIGNALED);
}

static void test_stale_done(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = sched_worker(add_worker(2, 1024, 0));
    worker_t *w2 = sched_worker(add_worker(2, 1024, 0));
    uint32_t j = submit("lordz", 1, 2);
    tick(0);
    EQ(sched_job(j)->worker_id, w1->id);

    int nev = out_stub_nevents;
    done(w2->id, j, RESULT_COMPLETED, END_EXITED, 0, 0, "exit code 0");  /* wrong worker */
    EQ(st(j), JOB_RUNNING);
    EQ(w1->free_cores, 1);
    EQ(w2->free_cores, 2);
    EQ(out_stub_nevents, nev);

    done(w1->id, 999, RESULT_COMPLETED, END_EXITED, 0, 0, "x");          /* unknown job */
    sched_job_started(w2->id, j, 77);                                    /* wrong worker */
    EQ(sched_job(j)->pid, -1);
    EQ(out_stub_nevents, nev);
}

static void test_once_per_second(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));
    w->conn_open = false;                     /* cannot qualify yet */
    uint32_t j = submit("lordz", 1, 2);
    tick(0);                                  /* triggered pass: nothing fits */
    EQ(st(j), JOB_QUEUED);

    w->conn_open = true;                      /* changed WITHOUT pass_request() */
    tick(500);
    EQ(st(j), JOB_QUEUED);                    /* no trigger, < 1 s: no pass */
    tick(1000);
    EQ(st(j), JOB_RUNNING);                   /* 1 s rule fired */
}

static void test_migrated_from(void)
{
    reset(ALGO_FIFO);
    add_worker(2, 1024, 0);
    add_worker(2, 1024, 0);
    uint32_t j = submit("lordz", 1, 2);
    sched_job(j)->migrated_from = 1001;
    tick(0);
    EQ(sched_job(j)->worker_id, 1002);        /* avoided the worker it left */
    EQ(sched_job(j)->migrated_from, -1);      /* hint consumed */

    reset(ALGO_FIFO);
    add_worker(2, 1024, 0);
    j = submit("lordz", 1, 2);
    sched_job(j)->migrated_from = 1001;
    tick(0);
    EQ(sched_job(j)->worker_id, 1001);        /* only option: allowed back */
}

static void test_attempt_event_and_fresh_run(void)
{
    reset(ALGO_FIFO);
    add_worker(2, 1024, 0);
    uint32_t j = submit("lordz", 1, 2);
    job_t *jj = sched_job(j);
    jj->attempt = 2;                          /* as if rescued once (B4) */
    strlcpy_osn(jj->diagnosis, "old", sizeof jj->diagnosis);
    jj->exit_code = 9;
    tick(0);
    CHECK(out_stub_find_event("Job 1 (attempt 2) RUNNING on Worker 1001.") >= 0);
    CHECK_EQ_STR(jj->diagnosis, "");
    EQ(jj->exit_code, 0);
    EQ(out_stub_starts[0].attempt, 2);
}

static void test_reserved_worker(void)
{
    reset(ALGO_PRIORITY);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));
    uint32_t other = submit("mdot", 1, 2);
    uint32_t holder = submit("lordz", 1, 2);
    w->reserved_for_job = holder;             /* preemption in flight (B7) */
    tick(0);
    EQ(st(other), JOB_QUEUED);
    EQ(st(holder), JOB_RUNNING);
}

static void test_cancelled_while_running(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));
    uint32_t j = submit("lordz", 2, 2);
    tick(0);
    job_t *jj = sched_job(j);

    /* What B5's cancel does: CANCELLED now, cores stay booked. */
    jj->kill_pending = true;
    jj->kill_reason = KILL_CANCEL;
    core_job_set_state(jj, JOB_CANCELLED, 0, "requested by mdot");
    uint32_t next = submit("kaush", 1, 2);
    tick(1000);
    EQ(st(next), JOB_QUEUED);                 /* no double booking */
    EQ(w->free_cores, 0);

    int nev = out_stub_nevents;
    done(w->id, j, RESULT_KILLED, END_CANCELLED, 0, 9, "Cancelled");
    EQ(st(j), JOB_CANCELLED);                 /* unchanged, no new event */
    EQ(out_stub_nevents, nev);
    CHECK(!jj->kill_pending);
    EQ(w->free_cores, 2);                     /* freed on confirmation */
    tick(1001);
    EQ(st(next), JOB_RUNNING);
}

static void test_waiting_never_scheduled(void)
{
    reset(ALGO_FIFO);
    add_worker(2, 1024, 0);
    job_spec_t s;
    memset(&s, 0, sizeof s);
    strlcpy_osn(s.path, "/x/step2", sizeof s.path);
    s.cores = 1; s.ram_mb = 64; s.time_s = 5; s.prio = 2;
    s.ndeps = 1; s.deps[0] = 42;
    uint32_t id = 0;
    char err[128];
    EQ(sched_submit(&s, "lordz", &id, err, sizeof err), SUBMIT_OK);
    tick(0);
    tick(5000);
    EQ(st(id), JOB_WAITING);
    EQ(out_stub_nstarts, 0);
    EQ(sched_release_waiting(id), 0);
    tick(5001);
    EQ(st(id), JOB_RUNNING);
}

static void test_bare_and_binary_flag(void)
{
    reset(ALGO_FIFO);
    add_worker(4, 2048, 0);
    submit_full("lordz", "ls", 1, 64, 2, 0);
    submit_full("lordz", "/x/hello", 1, 64, 2, 0);
    tick(0);
    EQ(out_stub_nstarts, 2);
    CHECK(out_stub_starts[0].has_binary);     /* bare: nothing to transfer */
    CHECK(!out_stub_starts[1].has_binary);    /* file, not cached yet */
}

static void test_drained_worker_gone(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));
    uint32_t j = submit("lordz", 1, 2);
    tick(0);
    sched_worker_draining(w->id);
    EQ(w->state, W_DRAINING);
    uint32_t j2 = submit("lordz", 1, 2);
    tick(1);
    EQ(st(j2), JOB_QUEUED);                   /* DRAINING gets no new jobs */
    w->conn_open = false;                     /* closed before the last report */
    done(w->id, j, RESULT_COMPLETED, END_EXITED, 0, 0, "exit code 0");
    EQ(w->state, W_GONE);
    EQ(st(j), JOB_COMPLETED);
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_fifo_head_of_line();
    test_priority_skips();
    test_priority_order();
    test_aging();
    test_resources_and_gpus();
    test_only_alive_connected();
    test_events_and_logs();
    test_stale_done();
    test_once_per_second();
    test_migrated_from();
    test_attempt_event_and_fresh_run();
    test_reserved_worker();
    test_cancelled_while_running();
    test_waiting_never_scheduled();
    test_bare_and_binary_flag();
    test_drained_worker_gone();
    sched_init(ALGO_FIFO);
    return CHECK_SUMMARY();
}

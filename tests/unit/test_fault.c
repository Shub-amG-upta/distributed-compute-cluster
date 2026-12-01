/* test_fault.c — B4: heartbeat timeouts, rescue with retry limit, draining. */
#include "btest.h"
#include "control.h"

static void quiet_begin(int *saved)
{
    fflush(stdout);
    *saved = dup(STDOUT_FILENO);
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) { dup2(fd, STDOUT_FILENO); close(fd); }
}
static void quiet_end(int saved)
{
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
}

/* Tick at t where only `alive` keeps heartbeating (NULL = nobody). */
static void tick_only(int64_t t, worker_t *alive)
{
    t_now = t;
    if (alive != NULL)
        alive->last_hb_ms = t;
    pass_request();
    sched_tick(t);
}

static void test_suspect_dead_rescue(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(2, 1024, 0);
    worker_t *w2 = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ .user = "lordz" });
    tick_at(0, true);
    EQ(sched_job(j)->worker_id, 1001);

    tick_only(2400, w2);
    EQ(w1->state, W_ALIVE);                     /* 2.4 s: inside the grace */

    capture_begin();
    tick_only(2600, w2);
    const char *log = capture_end();
    EQ(w1->state, W_SUSPECTED);                 /* 2.6 s: one miss */
    EQ(w1->missed, 1);
    CHECK(strstr(log, "Worker 1001 ALIVE -> SUSPECTED (1 missed heartbeat)") != NULL);
    EQ(out_stub_count_events("WARNING: Worker 1001 SUSPECTED (missed heartbeat)."), 1);
    EQ(out_stub_events[out_stub_find_event("SUSPECTED")].user[0], 'l');

    t_now = 3000;
    m_heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    hb.cpu_load = 61;
    sched_worker_heartbeat(w1->id, &hb);        /* back to ALIVE, CPU 61% */
    EQ(w1->cpu_load, 61);
    EQ(w1->state, W_ALIVE);

    /* Silent from 3.0 s: SUSPECTED at 5.5 s, DEAD at 3.0 + 6.5 = 9.5 s. */
    tick_only(5600, w2);
    EQ(w1->state, W_SUSPECTED);
    tick_only(9400, w2);
    EQ(w1->state, W_SUSPECTED);

    capture_begin();
    tick_only(9500, w2);
    log = capture_end();
    EQ(w1->state, W_DEAD);
    EQ(w1->cpu_load, 0);                        /* no stale CPU % in `nodes` */
    CHECK(strstr(log, "Worker 1001 SUSPECTED -> DEAD (3 missed heartbeats)") != NULL);
    CHECK(strstr(log, "Job 1 RUNNING -> LOST -> QUEUED") != NULL);
    CHECK(!w1->conn_open);
    EQ(out_stub_ndisconnects, 1);
    EQ(out_stub_disconnects[0], 1001);
    EQ(w1->njobs, 0);

    /* Spec 4C event order, then the same tick's pass restarts it elsewhere. */
    int e_dead = out_stub_find_event("WARNING: Worker 1001 DEAD.");
    int e_back = out_stub_find_event("Job 1 (attempt 1) moved back to QUEUED.");
    int e_run2 = out_stub_find_event("Job 1 (attempt 2) RUNNING on Worker 1002.");
    CHECK(e_dead >= 0 && e_back > e_dead && e_run2 > e_back);
    EQ(sched_job(j)->attempt, 2);
    EQ(sched_job(j)->worker_id, 1002);

    /* Late reports from the dead worker change nothing (decision 7). */
    report_done(1001, j, RESULT_COMPLETED, END_EXITED);
    EQ(st(j), JOB_RUNNING);
    heartbeat(w1);
    EQ(w1->state, W_DEAD);

    /* It is never declared dead twice. */
    tick_only(30000, w2);
    EQ(out_stub_ndisconnects, 1);
}

static void test_failed_permanent(void)
{
    reset(ALGO_FIFO);
    uint32_t j = submit_job((bt_job_t){ .user = "mdot" });
    int64_t t = 0;
    for (int round = 1; round <= 3; round++) {
        worker_t *w = add_worker(2, 1024, 0);
        w->last_hb_ms = t;
        tick_only(t, w);
        EQ(st(j), JOB_RUNNING);
        EQ(sched_job(j)->attempt, round);
        t += 7000;                              /* silent for 7 s: DEAD */
        capture_begin();
        tick_only(t, NULL);
        const char *log = capture_end();
        EQ(w->state, W_DEAD);
        if (round < 3) {
            EQ(st(j), JOB_QUEUED);
            CHECK(strstr(log, "RUNNING -> LOST -> QUEUED") != NULL);
        } else {
            CHECK(strstr(log, "Job 1 RUNNING -> LOST -> FAILED_PERMANENT") != NULL);
        }
    }
    EQ(st(j), JOB_FAILED_PERMANENT);
    EQ(sched_job(j)->attempt, 3);
    CHECK(out_stub_find_event("Job 1 FAILED_PERMANENT (lost 3 times; retry limit reached).") >= 0);
    CHECK(strstr(sched_job(j)->diagnosis, "Lost with Worker 1003") != NULL);
}

static void test_rescue_above_cap(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(1, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ .cores = 1 });
    tick_at(0, true);
    EQ(st(j), JOB_RUNNING);

    int saved;
    quiet_begin(&saved);
    for (int i = 0; i < QUEUE_CAPACITY; i++)
        submit_job((bt_job_t){ .cores = 1 });
    quiet_end(saved);
    EQ(core_admitted_count(), QUEUE_CAPACITY);

    quiet_begin(&saved);
    tick_only(7000, NULL);                      /* w dies */
    quiet_end(saved);
    EQ(w->state, W_DEAD);
    EQ(st(j), JOB_QUEUED);                      /* never dropped */
    EQ(core_admitted_count(), QUEUE_CAPACITY + 1);
}

static void test_draining(void)
{
    /* Drain with a job running: no new work, finishes, leaves, nothing rescued. */
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    uint32_t a = submit_job((bt_job_t){ .user = "kaush" });
    tick_at(0, true);
    sched_worker_draining(w->id);
    EQ(w->state, W_DRAINING);
    CHECK(out_stub_find_event("Worker 1001 is DRAINING; your job will finish there.") >= 0);

    int nev = out_stub_nevents;
    sched_worker_draining(w->id);               /* second drain: ignored */
    EQ(out_stub_nevents, nev);

    uint32_t b = submit_job((bt_job_t){ .user = "kaush" });
    tick_at(1000, true);
    EQ(st(b), JOB_QUEUED);                      /* DRAINING gets no new jobs */

    report_done(w->id, a, RESULT_COMPLETED, END_EXITED);
    sched_worker_conn_closed(w->id);            /* W_BYE then close */
    EQ(w->state, W_GONE);
    EQ(out_stub_find_event("moved back to QUEUED"), -1);
    EQ(out_stub_ndisconnects, 0);
    tick_only(20000, NULL);
    EQ(w->state, W_GONE);                       /* GONE never becomes DEAD */

    /* Drain with 0 jobs + close: GONE at once. */
    reset(ALGO_FIFO);
    w = add_worker(2, 1024, 0);
    sched_worker_draining(w->id);
    sched_worker_conn_closed(w->id);
    EQ(w->state, W_GONE);

    /* Draining worker that goes silent with a job: a real failure, rescued. */
    reset(ALGO_FIFO);
    w = add_worker(2, 1024, 0);
    a = submit_job((bt_job_t){ .user = "kaush" });
    tick_at(0, true);
    sched_worker_draining(w->id);
    capture_begin();
    sched_worker_conn_closed(w->id);
    const char *log = capture_end();
    CHECK(strstr(log, "Worker 1001 connection closed; waiting for heartbeat timeout") != NULL);
    EQ(w->state, W_DRAINING);
    tick_only(7000, NULL);
    EQ(w->state, W_DEAD);
    CHECK(out_stub_find_event("Job 1 (attempt 1) moved back to QUEUED.") >= 0);
}

static void test_conn_closed_not_draining(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    sched_worker_conn_closed(w->id);
    EQ(w->state, W_ALIVE);                      /* heartbeat timer decides */
    uint32_t j = submit_job((bt_job_t){ 0 });
    tick_only(1000, NULL);
    EQ(st(j), JOB_QUEUED);                      /* closed: can't be used */
    tick_only(7000, NULL);
    EQ(w->state, W_DEAD);
    EQ(out_stub_ndisconnects, 0);               /* already closed: no 2nd close */
}

static void test_kill_in_flight_when_worker_dies(void)
{
    /* Cancelled with the kill pending: stays CANCELLED, not re-queued. */
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ .cores = 2 });
    tick_at(0, true);
    char msg[256];
    EQ(sched_cancel(j, "mdot", msg, sizeof msg), 0);
    tick_only(7000, NULL);
    EQ(w->state, W_DEAD);
    EQ(st(j), JOB_CANCELLED);
    CHECK(!sched_job(j)->kill_pending);
    EQ(core_queue_count(), 0);

    /* Migrating when the worker dies: re-queued, attempt NOT used. */
    reset(ALGO_FIFO);
    w = add_worker(2, 1024, 0);
    j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);
    tick_only(7000, NULL);
    EQ(st(j), JOB_QUEUED);
    EQ(sched_job(j)->attempt, 1);
    EQ(sched_job(j)->migrated_from, 1001);
    CHECK(out_stub_find_event("Job 1 stopped on Worker 1001 and moved back to QUEUED") >= 0);
}

static void test_jump_emits_suspected_then_dead(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    submit_job((bt_job_t){ .user = "lordz" });
    tick_at(0, true);                           /* last heartbeat at 0 */
    capture_begin();
    t_now = 7000;
    sched_tick(7000);                           /* one tick, 3 misses at once */
    const char *log = capture_end();
    EQ(w->state, W_DEAD);
    int s_ev = out_stub_find_event("WARNING: Worker 1001 SUSPECTED (missed heartbeat).");
    int d_ev = out_stub_find_event("WARNING: Worker 1001 DEAD.");
    CHECK(s_ev >= 0 && d_ev >= 0 && s_ev < d_ev);
    CHECK(strstr(log, "Worker 1001 ALIVE -> SUSPECTED") != NULL);
    CHECK(strstr(log, "Worker 1001 SUSPECTED -> DEAD") != NULL);
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_suspect_dead_rescue();
    test_failed_permanent();
    test_rescue_above_cap();
    test_draining();
    test_conn_closed_not_draining();
    test_kill_in_flight_when_worker_dies();
    test_jump_emits_suspected_then_dead();
    sched_init(ALGO_FIFO);
    return CHECK_SUMMARY();
}

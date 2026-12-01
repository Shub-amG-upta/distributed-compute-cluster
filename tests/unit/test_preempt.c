/* test_preempt.c — B7: preemption victims, hold, reservation (spec 10). */
#include "btest.h"
#include "preempt.h"

static bt_job_t victim(const char *user, uint32_t cores, uint32_t prio)
{
    return (bt_job_t){ .user = user, .cores = cores, .prio = prio, .preemptible = true };
}

static void test_lowest_priority_first_and_hold(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4, 4096, 0);
    uint32_t a = submit_job(victim("mdot", 2, 3));          /* older, prio 3 */
    t_now = 10;
    uint32_t b = submit_job(victim("mdot", 2, 2));          /* newer, prio 2 */
    tick_at(10, true);
    EQ(st(a), JOB_RUNNING);
    EQ(st(b), JOB_RUNNING);

    uint32_t p = submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    capture_begin();
    tick_at(1000, true);
    const char *log = capture_end();
    EQ(out_stub_nkills, 1);                                 /* just enough */
    EQ(out_stub_kills[0].job_id, a);                        /* lowest priority */
    EQ(out_stub_kills[0].why, KILL_PREEMPT);
    CHECK(strstr(log, "Preempting Job 1 (user mdot, prio 3) on Worker 1001 for Job 3") != NULL);
    EQ(w->reserved_for_job, p);
    CHECK(sched_job(a)->preempt_hold);
    EQ(st(p), JOB_QUEUED);                                  /* victim still dying */

    tick_at(1100, true);
    EQ(out_stub_nkills, 1);                                 /* no extra kills meanwhile */

    report_done(w->id, a, RESULT_KILLED, END_PREEMPTED);
    EQ(st(a), JOB_QUEUED);
    EQ(sched_job(a)->attempt, 1);                           /* not a fault */
    CHECK(out_stub_find_event("Job 1 preempted on Worker 1001 for priority-1 Job 3; "
                              "moved back to QUEUED.") >= 0);

    /* FIFO: A is older and sorts FIRST, but the hold skips it. */
    capture_begin();
    tick_at(1200, true);
    log = capture_end();
    EQ(st(p), JOB_RUNNING);
    EQ(st(a), JOB_QUEUED);
    CHECK(strstr(log, "Released preemption hold for Job 3 (started)") != NULL);
    CHECK(!sched_job(a)->preempt_hold);
    EQ(w->reserved_for_job, 0);

    report_done(w->id, p, RESULT_COMPLETED, END_EXITED);
    tick_at(1300, true);
    EQ(st(a), JOB_RUNNING);                                 /* runs again later */
}

static void test_equal_priority_newest_first(void)
{
    reset(ALGO_PRIORITY);
    add_worker(4, 4096, 0);
    uint32_t a = submit_job(victim("mdot", 2, 2));
    t_now = 5;
    uint32_t b = submit_job(victim("mdot", 2, 2));
    tick_at(5, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 1);
    EQ(out_stub_kills[0].job_id, b);                        /* most recent */
    (void)a;
}

static void test_pruning(void)
{
    /* Need 2 cores. Victim order: A (prio 3, 1 core), then B (prio 2, 2 cores).
     * Greedy takes A then B; B alone is enough, so A is spared. */
    reset(ALGO_PRIORITY);
    add_worker(4, 4096, 0);
    uint32_t c = submit_job((bt_job_t){ .user = "kg", .cores = 1 });   /* not preemptible */
    uint32_t a = submit_job(victim("mdot", 1, 3));
    uint32_t b = submit_job(victim("mdot", 2, 2));
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 1);
    EQ(out_stub_kills[0].job_id, b);
    CHECK(!sched_job(a)->kill_pending);
    CHECK(!sched_job(c)->kill_pending);
}

static void test_who_cannot_preempt_or_be_preempted(void)
{
    /* Non-preemptible jobs are never victims. */
    reset(ALGO_PRIORITY);
    add_worker(2, 4096, 0);
    submit_job((bt_job_t){ .user = "kg", .cores = 2, .prio = 3 });
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 0);

    /* A prio-2 job never preempts. */
    reset(ALGO_PRIORITY);
    add_worker(2, 4096, 0);
    submit_job(victim("mdot", 2, 3));
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 2 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 0);

    /* An AGED prio-1 job (submitted as 3) never preempts (decision 1). */
    reset(ALGO_PRIORITY);
    add_worker(2, 4096, 0);
    submit_job(victim("mdot", 2, 3));
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 3 });
    tick_at(30000, true);                                   /* eff_prio is 1 by now */
    EQ(out_stub_nkills, 0);

    /* Bigger than any worker: no kills. */
    reset(ALGO_PRIORITY);
    add_worker(4, 4096, 0);
    submit_job(victim("mdot", 4, 3));
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 8, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 0);
}

static void test_fewest_victims_worker(void)
{
    reset(ALGO_PRIORITY);
    add_worker(2, 4096, 0);                                 /* 1001: two 1-core victims */
    submit_job(victim("mdot", 1, 3));
    submit_job(victim("mdot", 1, 3));
    tick_at(0, true);
    EQ(sched_worker(1001)->njobs, 2);
    add_worker(2, 4096, 0);                                 /* 1002: one 2-core victim */
    submit_job(victim("kaush", 2, 3));
    tick_at(10, true);
    EQ(sched_worker(1002)->njobs, 1);

    uint32_t p = submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 1);
    EQ(out_stub_kills[0].wid, 1002);
    EQ(sched_worker(1002)->reserved_for_job, p);
}

static void test_holder_cancelled(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 4096, 0);
    uint32_t a = submit_job(victim("mdot", 2, 3));
    tick_at(0, true);
    uint32_t p = submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    tick_at(1000, true);
    EQ(w->reserved_for_job, p);

    char msg[256];
    EQ(sched_cancel(p, "lordz", msg, sizeof msg), 0);
    EQ(w->reserved_for_job, 0);                             /* released */
    CHECK(!sched_job(a)->preempt_hold);

    report_done(w->id, a, RESULT_KILLED, END_PREEMPTED);
    EQ(st(a), JOB_QUEUED);
    tick_at(1100, true);
    EQ(st(a), JOB_RUNNING);                                 /* free to run again */
}

static void test_fifo_stops_after_preempt(void)
{
    reset(ALGO_FIFO);
    add_worker(4, 4096, 0);                                 /* full of a victim */
    add_worker(1, 4096, 0);                                 /* 1 free core */
    submit_job(victim("mdot", 4, 3));
    tick_at(0, true);
    EQ(sched_worker(1001)->njobs, 1);
    uint32_t p = submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    uint32_t q = submit_job((bt_job_t){ .user = "kaush", .cores = 1, .prio = 2 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 1);                                 /* 5a: preempt */
    EQ(st(q), JOB_QUEUED);                                  /* 5b: FIFO stops the pass */
    (void)p;
}

static void test_worker_dies_during_preemption(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 4096, 0);
    uint32_t a = submit_job(victim("mdot", 2, 3));
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "lordz", .cores = 2, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 1);

    t_now = 8000;                                           /* silent since 1 s */
    sched_tick(8000);
    EQ(w->state, W_DEAD);
    EQ(w->reserved_for_job, 0);
    EQ(st(a), JOB_QUEUED);                                  /* re-queued, not LOST */
    EQ(sched_job(a)->attempt, 1);
    CHECK(sched_job(a)->preempt_hold);                      /* holder hasn't started */
}

static void test_reservation_dropped_on_drain(void)
{
    /* Two 4-core workers, one preemptible 4-core job on each. */
    reset(ALGO_PRIORITY);
    worker_t *w1 = add_worker(4, 4096, 0);
    uint32_t v1 = submit_job(victim("mdot", 4, 3));
    tick_at(0, true);
    worker_t *w2 = add_worker(4, 4096, 0);
    uint32_t v2 = submit_job(victim("mdot", 4, 3));
    tick_at(10, true);
    EQ(sched_job(v1)->worker_id, 1001);
    EQ(sched_job(v2)->worker_id, 1002);

    uint32_t h = submit_job((bt_job_t){ .user = "lordz", .cores = 4, .prio = 1 });
    tick_at(1000, true);
    EQ(out_stub_nkills, 1);
    EQ(out_stub_kills[0].wid, 1001);
    EQ(w1->reserved_for_job, h);

    /* 1001 drains, confirms the victim's death, then leaves. */
    sched_worker_draining(w1->id);
    EQ(w1->reserved_for_job, 0);                            /* dropped at once */
    report_done(w1->id, v1, RESULT_KILLED, END_PREEMPTED);
    sched_worker_conn_closed(w1->id);
    EQ(w1->state, W_GONE);
    CHECK(sched_job(v1)->preempt_hold);                     /* still held: correct */

    for (int i = 1; i <= 3; i++)
        tick_at(1000 + 100 * i, true);
    EQ(out_stub_nkills, 2);                                 /* a new plan ... */
    EQ(out_stub_kills[1].wid, 1002);                        /* ... on 1002 */
    EQ(out_stub_kills[1].job_id, v2);
    EQ(w2->reserved_for_job, h);
}

static void test_try_ignores_reservation_on_dead_worker(void)
{
    /* Safety net: even if a reservation were left on a non-ALIVE worker,
     * preempt_try must still plan elsewhere. */
    reset(ALGO_PRIORITY);
    worker_t *w1 = add_worker(4, 4096, 0);
    add_worker(4, 4096, 0);
    submit_job(victim("mdot", 4, 3));
    tick_at(0, true);
    submit_job(victim("mdot", 4, 3));
    tick_at(10, true);
    uint32_t h = submit_job((bt_job_t){ .user = "lordz", .cores = 4, .prio = 1 });
    w1->state = W_DRAINING;                                 /* bypass core on purpose */
    w1->reserved_for_job = h;
    CHECK(preempt_try(sched_job(h), 1000));
    EQ(out_stub_kills[out_stub_nkills - 1].wid, 1002);
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_lowest_priority_first_and_hold();
    test_equal_priority_newest_first();
    test_pruning();
    test_who_cannot_preempt_or_be_preempted();
    test_fewest_victims_worker();
    test_holder_cancelled();
    test_fifo_stops_after_preempt();
    test_worker_dies_during_preemption();
    test_reservation_dropped_on_drain();
    test_try_ignores_reservation_on_dead_worker();
    sched_init(ALGO_FIFO);
    return CHECK_SUMMARY();
}

/* test_control.c — B5: cancel, migrate, checkpoint store. */
#include "btest.h"
#include "choose.h"

static void put_ckpt(worker_t *w, uint32_t j, const char *text)
{
    sched_job_checkpoint(w->id, j, (const uint8_t *)text, (uint32_t)strlen(text));
}

static void test_cancel_queued_and_waiting(void)
{
    reset(ALGO_FIFO);
    uint32_t q = submit_job((bt_job_t){ .user = "lordz" });
    char msg[256];

    capture_begin();
    EQ(sched_cancel(q, "mdot", msg, sizeof msg), 0);
    const char *log = capture_end();
    CHECK_EQ_STR(msg, "[Client] Job 1 cancelled (was QUEUED).\n");
    EQ(st(q), JOB_CANCELLED);
    CHECK(strstr(log, "Job 1 QUEUED -> CANCELLED (requested by mdot)") != NULL);
    int e = out_stub_find_event("Job 1 QUEUED -> CANCELLED (requested by mdot).");
    CHECK(e >= 0);
    if (e >= 0)
        CHECK_EQ_STR(out_stub_events[e].user, "lordz");   /* owner gets it */
    EQ(core_queue_count(), 0);
    EQ(core_admitted_count(), 0);

    job_spec_t s;
    memset(&s, 0, sizeof s);
    strlcpy_osn(s.path, "/x/step2", sizeof s.path);
    s.cores = 1; s.ram_mb = 64; s.time_s = 5; s.prio = 2; s.ndeps = 1; s.deps[0] = 42;
    uint32_t wj = 0;
    char err[64];
    sched_submit(&s, "lordz", &wj, err, sizeof err);
    EQ(sched_cancel(wj, "lordz", msg, sizeof msg), 0);
    CHECK_EQ_STR(msg, "[Client] Job 2 cancelled (was WAITING).\n");
    CHECK(out_stub_find_event("Job 2 WAITING -> CANCELLED (requested by lordz).") >= 0);

    EQ(sched_cancel(99, "kg", msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: no such job 99.\n");
    EQ(sched_cancel(q, "kg", msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: Job 1 is already CANCELLED.\n");
    EQ(sched_cancel(q, "kg", NULL, 0), -1);                 /* NULL reply buffer is fine */
}

static void test_cancel_running(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ .user = "lordz", .cores = 2 });
    tick_at(0, true);
    char msg[256];

    capture_begin();
    EQ(sched_cancel(j, "mdot", msg, sizeof msg), 0);
    const char *log = capture_end();
    CHECK_EQ_STR(msg, "[Client] Kill sent to Worker 1001; Job 1 cancelled.\n");
    CHECK(strstr(log, "Job 1 RUNNING -> CANCELLED (kill sent, requested by mdot)") != NULL);
    EQ(st(j), JOB_CANCELLED);
    EQ(out_stub_nkills, 1);
    EQ(out_stub_kills[0].wid, 1001);
    EQ(out_stub_kills[0].why, KILL_CANCEL);
    CHECK(out_stub_find_event("Job 1 RUNNING -> CANCELLED (requested by mdot).") >= 0);

    /* Decision 11: cores stay booked until the worker confirms. */
    EQ(w->free_cores, 0);
    uint32_t next = submit_job((bt_job_t){ .cores = 1 });
    tick_at(1000, true);
    EQ(st(next), JOB_QUEUED);

    int nev = out_stub_nevents;
    report_done(w->id, j, RESULT_KILLED, END_CANCELLED);
    EQ(w->free_cores, 2);
    EQ(st(j), JOB_CANCELLED);
    EQ(out_stub_nevents, nev);                              /* no second event */
    tick_at(1001, true);
    EQ(st(next), JOB_RUNNING);
}

static void test_migrate_with_checkpoints(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(2, 1024, 0);
    add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ .user = "legz" });
    tick_at(0, true);
    EQ(sched_job(j)->worker_id, 1001);

    capture_begin();
    put_ckpt(w1, j, "count 10\n");
    put_ckpt(w1, j, "count 20\n");
    const char *log = capture_end();
    CHECK(strstr(log, "Job 1 checkpoint #2 (9 bytes) from Worker 1001") != NULL);
    EQ(sched_job(j)->ckpt_seq, 2);

    char msg[256];
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);
    CHECK_EQ_STR(msg, "[Client] Migrating Job 1 off Worker 1001. It will resume from checkpoint #2.\n");
    EQ(out_stub_kills[0].why, KILL_MIGRATE);
    EQ(st(j), JOB_RUNNING);                                 /* until the worker reports */

    EQ(sched_migrate(j, "legz", msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: Job 1 is already being stopped.\n");

    put_ckpt(w1, j, "count 23\n");                          /* final, written on SIGTERM */
    report_done(w1->id, j, RESULT_KILLED, END_MIGRATED);
    EQ(st(j), JOB_QUEUED);
    EQ(sched_job(j)->attempt, 1);                           /* no attempt used */
    EQ(sched_job(j)->migrated_from, 1001);
    CHECK(out_stub_find_event("Job 1 stopped on Worker 1001 and moved back to QUEUED; "
                              "it resumes from checkpoint #3.") >= 0);

    tick_at(1000, true);
    EQ(sched_job(j)->worker_id, 1002);                      /* avoided its old worker */
    EQ(out_stub_starts[out_stub_nstarts - 1].ckpt_len, 9);  /* Track A sends it first */
    EQ(memcmp(sched_job(j)->ckpt, "count 23\n", 9), 0);

    /* Only one worker: it goes back to the same one. */
    reset(ALGO_FIFO);
    w1 = add_worker(2, 1024, 0);
    j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);
    CHECK_EQ_STR(msg, "[Client] Migrating Job 1 off Worker 1001. It has no checkpoint yet; "
                      "it will restart from the beginning.\n");
    report_done(w1->id, j, RESULT_KILLED, END_MIGRATED);
    CHECK(out_stub_find_event("it restarts from the beginning (no checkpoint).") >= 0);
    tick_at(1000, true);
    EQ(sched_job(j)->worker_id, 1001);
}

static void test_migrate_edges(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    char msg[256];
    EQ(sched_migrate(5, "kg", msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: no such job 5.\n");

    uint32_t q = submit_job((bt_job_t){ .cores = 4 });       /* can't fit: stays QUEUED */
    tick_at(0, true);
    EQ(sched_migrate(q, "kg", msg, sizeof msg), -1);
    CHECK_EQ_STR(msg, "[Client] Error: Job 1 is not RUNNING (state QUEUED).\n");

    /* Finished on its own during the 2 s grace: COMPLETED. */
    reset(ALGO_FIFO);
    w = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);
    EQ(sched_migrate(j, "kg", msg, sizeof msg), 0);
    report_done(w->id, j, RESULT_COMPLETED, END_EXITED);
    EQ(st(j), JOB_COMPLETED);
    CHECK(out_stub_find_event("Job 1 COMPLETED successfully.") >= 0);
}

static void test_checkpoint_store(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(2, 1024, 0);
    worker_t *w2 = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);

    put_ckpt(w2, j, "wrong worker");                        /* doesn't hold it */
    EQ(sched_job(j)->ckpt_seq, 0);

    static uint8_t big[CKPT_MAX_BYTES + 1];
    sched_job_checkpoint(w1->id, j, big, sizeof big);       /* too large */
    EQ(sched_job(j)->ckpt_seq, 0);
    sched_job_checkpoint(w1->id, j, big, 0);                /* empty */
    EQ(sched_job(j)->ckpt_seq, 0);

    char buf[] = "count 7\n";
    t_now = 4321;
    sched_job_checkpoint(w1->id, j, (const uint8_t *)buf, 8);
    buf[0] = 'X';                                           /* caller's buffer is reused */
    EQ(sched_job(j)->ckpt[0], 'c');                         /* we kept our own copy */
    EQ(sched_job(j)->ckpt_len, 8);
    EQ(sched_job(j)->ckpt_ms, 4321);

    /* Survives a rescue: the next start carries it. */
    w2->last_hb_ms = 7000;
    t_now = 7000;
    pass_request();
    sched_tick(7000);                                       /* w1 silent: DEAD */
    EQ(w1->state, W_DEAD);
    EQ(sched_job(j)->worker_id, 1002);
    EQ(sched_job(j)->ckpt_seq, 1);
    EQ(out_stub_starts[out_stub_nstarts - 1].ckpt_len, 8);

    /* A late checkpoint from the dead worker is ignored. */
    put_ckpt(w1, j, "late");
    EQ(sched_job(j)->ckpt_seq, 1);
}

static void test_cancel_diagnosis_survives_done(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ .user = "lordz" });
    tick_at(0, true);
    char msg[256];
    EQ(sched_cancel(j, "mdot", msg, sizeof msg), 0);
    report_done(w->id, j, RESULT_KILLED, END_CANCELLED);   /* diagnosis "Killed" */
    CHECK_EQ_STR(sched_job(j)->diagnosis, "Cancelled by mdot");
    EQ(sched_job(j)->end_reason, END_CANCELLED);            /* real outcome still stored */

    /* B3's 3rd-miss failure keeps its reason too. */
    reset(ALGO_FIFO);
    w = add_worker(2, 1024, 0);
    worker_add_hash(w, "4444444444444444444444444444444444444444444444444444444444444444");
    job_spec_t s;
    memset(&s, 0, sizeof s);
    strlcpy_osn(s.path, "/x/hello", sizeof s.path);
    strlcpy_osn(s.hash, "4444444444444444444444444444444444444444444444444444444444444444", sizeof s.hash);
    s.cores = 1; s.ram_mb = 64; s.time_s = 10; s.prio = 2;
    uint32_t id = 0;
    char err[64];
    sched_submit(&s, "kg", &id, err, sizeof err);
    tick_at(0, true);
    for (int i = 0; i < 3; i++)
        sched_worker_cache_miss(w->id, id, s.hash);
    EQ(st(id), JOB_FAILED);
    report_done(w->id, id, RESULT_KILLED, END_CANCELLED);
    CHECK_EQ_STR(sched_job(id)->diagnosis, "Binary could not be delivered (3 cache misses)");
}

static void test_checkpoint_freed_when_final(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);
    put_ckpt(w, j, "count 5\n");
    report_done(w->id, j, RESULT_COMPLETED, END_EXITED);
    EQ(st(j), JOB_COMPLETED);
    CHECK(sched_job(j)->ckpt == NULL);
    EQ(sched_job(j)->ckpt_len, 0);
    EQ(sched_job(j)->ckpt_seq, 1);              /* status still knows #1 */

    /* Migrate -> QUEUED keeps it: the job will run again. */
    reset(ALGO_FIFO);
    w = add_worker(2, 1024, 0);
    j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);
    put_ckpt(w, j, "count 5\n");
    char msg[256];
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);
    report_done(w->id, j, RESULT_KILLED, END_MIGRATED);
    EQ(st(j), JOB_QUEUED);
    CHECK(sched_job(j)->ckpt != NULL);
    EQ(sched_job(j)->ckpt_len, 8);
}

static void test_checkpoint_ignored_when_final(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(2, 1024, 0);
    uint32_t j = submit_job((bt_job_t){ 0 });
    tick_at(0, true);
    put_ckpt(w, j, "count 3\n");
    EQ(sched_job(j)->ckpt_seq, 1);
    char msg[256];
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);
    EQ(sched_cancel(j, "legz", msg, sizeof msg), 0);    /* CANCELLED, kill pending */
    EQ(sched_job(j)->ckpt_len, 0);                      /* freed on CANCELLED (fix 5) */
    put_ckpt(w, j, "count 4\n");                       /* final checkpoint arrives */
    EQ(sched_job(j)->ckpt_seq, 1);                      /* not counted */
    EQ(sched_job(j)->ckpt_len, 0);
    CHECK(sched_job(j)->ckpt == NULL);                  /* nothing re-allocated */
    report_done(w->id, j, RESULT_KILLED, END_CANCELLED);
    EQ(sched_job(j)->ckpt_len, 0);
    EQ(st(j), JOB_CANCELLED);
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_cancel_queued_and_waiting();
    test_cancel_running();
    test_migrate_with_checkpoints();
    test_migrate_edges();
    test_checkpoint_store();
    test_cancel_diagnosis_survives_done();
    test_checkpoint_freed_when_final();
    test_checkpoint_ignored_when_final();
    sched_init(ALGO_FIFO);
    return CHECK_SUMMARY();
}

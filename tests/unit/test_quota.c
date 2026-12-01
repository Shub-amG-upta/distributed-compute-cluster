/* test_quota.c — B6: fair-share user quotas (spec 11). */
#include "btest.h"
#include "quota.h"

static int count_in(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = strstr(hay, needle); p != NULL; p = strstr(p + 1, needle))
        n++;
    return n;
}

static void test_spec_example(void)
{
    /* Spec 11: one 4-core worker; mdot runs a 3-core job and has a 2-core job
     * queued; kaush submits a 1-core job => kaush's job runs (under FIFO too). */
    reset(ALGO_FIFO);
    add_worker(4, 4096, 0);
    uint32_t big = submit_job((bt_job_t){ .user = "mdot", .cores = 3 });
    tick_at(0, true);
    EQ(st(big), JOB_RUNNING);
    uint32_t m2 = submit_job((bt_job_t){ .user = "mdot", .cores = 2 });
    uint32_t k1 = submit_job((bt_job_t){ .user = "kaush", .cores = 1 });

    capture_begin();
    tick_at(1000, true);
    const char *log = capture_end();
    EQ(st(k1), JOB_RUNNING);
    EQ(st(m2), JOB_QUEUED);
    EQ(count_in(log, "Skipping Job 2 (user mdot, quota exceeded) in favor of Job 3 (user kaush)"), 1);

    /* Not logged again on later ticks (the pair is gone: Job 3 left QUEUED,
     * and nobody else is waiting, so Job 2 is no longer skipped at all). */
    capture_begin();
    for (int i = 0; i < 20; i++)
        tick_at(1100 + 100 * i, true);
    log = capture_end();
    EQ(count_in(log, "Skipping"), 0);
}

static void test_exactly_half_is_not_over(void)
{
    reset(ALGO_FIFO);
    add_worker(4, 4096, 0);
    submit_job((bt_job_t){ .user = "mdot", .cores = 2 });
    tick_at(0, true);
    uint32_t m = submit_job((bt_job_t){ .user = "mdot", .cores = 1 });
    uint32_t k = submit_job((bt_job_t){ .user = "kaush", .cores = 1 });
    capture_begin();
    tick_at(1000, true);
    const char *log = capture_end();
    EQ(st(m), JOB_RUNNING);                     /* 2 of 4 = 50%: not over */
    EQ(st(k), JOB_RUNNING);
    EQ(count_in(log, "Skipping"), 0);
}

static void test_no_one_else_waiting(void)
{
    reset(ALGO_PRIORITY);
    add_worker(4, 4096, 0);
    submit_job((bt_job_t){ .user = "mdot", .cores = 3 });
    tick_at(0, true);
    uint32_t m = submit_job((bt_job_t){ .user = "mdot", .cores = 1 });
    capture_begin();
    tick_at(1000, true);
    const char *log = capture_end();
    EQ(st(m), JOB_RUNNING);                     /* over quota, but nobody waits */
    EQ(count_in(log, "Skipping"), 0);
}

static void test_skips_higher_priority(void)
{
    reset(ALGO_PRIORITY);
    add_worker(4, 4096, 0);
    submit_job((bt_job_t){ .user = "mdot", .cores = 3, .prio = 2 });
    tick_at(0, true);
    uint32_t hi = submit_job((bt_job_t){ .user = "mdot", .cores = 1, .prio = 1 });
    uint32_t lo = submit_job((bt_job_t){ .user = "kaush", .cores = 1, .prio = 3 });
    capture_begin();
    tick_at(1000, true);
    const char *log = capture_end();
    EQ(st(lo), JOB_RUNNING);                    /* prio 3 runs ... */
    EQ(st(hi), JOB_QUEUED);                     /* ... the over-quota prio 1 waits */
    EQ(count_in(log, "Skipping Job 2 (user mdot, quota exceeded) in favor of Job 3 (user kaush)"), 1);
}

static void test_new_pair_logged_again(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4, 4096, 0);
    submit_job((bt_job_t){ .user = "mdot", .cores = 3 });        /* 1 */
    tick_at(0, true);
    submit_job((bt_job_t){ .user = "mdot", .cores = 2 });        /* 2 */
    uint32_t k3 = submit_job((bt_job_t){ .user = "kaush", .cores = 1 });
    tick_at(1000, true);
    EQ(st(k3), JOB_RUNNING);

    uint32_t k4 = submit_job((bt_job_t){ .user = "kaush", .cores = 1 });
    capture_begin();
    tick_at(2000, true);
    const char *log = capture_end();
    EQ(st(k4), JOB_QUEUED);                     /* worker is full */
    EQ(count_in(log, "Skipping Job 2 (user mdot, quota exceeded) in favor of Job 4 (user kaush)"), 1);

    capture_begin();
    tick_at(3000, true);
    log = capture_end();
    EQ(count_in(log, "Skipping"), 0);           /* same pair: once only */
    (void)w;
}

static void test_total_excludes_dead_only(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4, 4096, 0);
    worker_t *w2 = add_worker(4, 4096, 0);
    uint32_t big = submit_job((bt_job_t){ .user = "mdot", .cores = 3 });
    tick_at(0, true);
    EQ(sched_job(big)->worker_id, w1->id);
    uint32_t m = submit_job((bt_job_t){ .user = "mdot", .cores = 1 });
    uint32_t k = submit_job((bt_job_t){ .user = "kaush", .cores = 1 });
    job_t *order[2] = { sched_job(m), sched_job(k) };

    /* total = 8 (both workers): 3 of 8 is not over. */
    quota_pass_begin(0);
    quota_set_order(order, 2);
    CHECK(!quota_should_skip(sched_job(m)));

    /* DRAINING still counts (decision 14): still not over. */
    core_worker_set_state(w2, W_DRAINING, "test");
    quota_pass_begin(0);
    quota_set_order(order, 2);
    CHECK(!quota_should_skip(sched_job(m)));

    /* DEAD doesn't: total = 4, 3 of 4 is over and kaush is waiting. */
    core_worker_set_state(w2, W_DEAD, "test");
    quota_pass_begin(0);
    quota_set_order(order, 2);
    CHECK(quota_should_skip(sched_job(m)));
    CHECK(!quota_should_skip(sched_job(k)));    /* kaush holds nothing */
    quota_set_order(NULL, 0);
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_spec_example();
    test_exactly_half_is_not_over();
    test_no_one_else_waiting();
    test_skips_higher_priority();
    test_new_pair_logged_again();
    test_total_excludes_dead_only();
    sched_init(ALGO_FIFO);
    return CHECK_SUMMARY();
}

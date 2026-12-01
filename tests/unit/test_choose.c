/* test_choose.c — B3 unit tests: tiebreak order and logged reasons, the
 * per-worker hash set, inventory and cache-miss handling. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "../stubs/out_stub.h"
#include "core.h"
#include "pass.h"
#include "choose.h"
#include "names.h"
#include "log.h"
#include "util.h"

#define EQ(a, b) CHECK_EQ_INT((int)(a), (int)(b))

#define HASH_X "1111111111111111111111111111111111111111111111111111111111111111"
#define HASH_Y "2222222222222222222222222222222222222222222222222222222222222222"
#define HASH_Z "3333333333333333333333333333333333333333333333333333333333333333"

/* ---------- fake clock ---------- */
static int64_t t_now;
static int64_t fake_now(void) { return t_now; }

/* ---------- capture stdout ---------- */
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
    fputs(t_cap, stdout);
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

static void tick(int64_t t)
{
    t_now = t;
    pass_request();
    sched_tick(t);
}

static uint32_t submit_bin(const char *path, const char *hash, uint32_t cores)
{
    job_spec_t s;
    memset(&s, 0, sizeof s);
    strlcpy_osn(s.path, path, sizeof s.path);
    strlcpy_osn(s.hash, hash, sizeof s.hash);
    s.cores = cores;
    s.ram_mb = 64;
    s.time_s = 10;
    s.prio = 2;
    uint32_t id = 0;
    char err[256];
    return sched_submit(&s, "kg", &id, err, sizeof err) == SUBMIT_OK ? id : 0;
}

static worker_t *add_worker(uint32_t cores)
{
    m_register_t r;
    memset(&r, 0, sizeof r);
    r.cores = cores;
    r.ram_mb = 4096;
    strlcpy_osn(r.hostname, "testhost", sizeof r.hostname);
    return sched_worker(sched_worker_register(-1, &r));
}

/* Make w busy with n one-core filler jobs (bare command, so no hashes). */
static void make_busy(worker_t *w, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t id = submit_bin("sleep", "", 1);
        CHECK(core_worker_add_job(w, sched_job(id)) == 0);
        CHECK(core_job_set_state(sched_job(id), JOB_RUNNING, CORE_NOLOG, NULL) == 0);
    }
}

static void done(int32_t wid, uint32_t job_id, job_result_t result)
{
    m_job_done_t d;
    memset(&d, 0, sizeof d);
    d.job_id = job_id;
    d.result = (uint8_t)result;
    d.end_reason = result == RESULT_COMPLETED ? END_EXITED : END_CANCELLED;
    strlcpy_osn(d.diagnosis, "x", sizeof d.diagnosis);
    sched_job_done(wid, &d);
}

/* ====================================================================== */

static void test_cached_wins_between_idle(void)
{
    reset(ALGO_FIFO);
    add_worker(4);
    worker_t *w2 = add_worker(4);
    worker_add_hash(w2, HASH_X);
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);

    capture_begin();
    tick(0);
    const char *log = capture_end();
    EQ(sched_job(j)->worker_id, 1002);
    CHECK(strstr(log, "Job 1 -> Worker 1002 (chosen over 1001: binary cached vs not cached, both idle)") != NULL);
    CHECK(out_stub_starts[0].has_binary);       /* no transfer needed */
}

static void test_second_run_lands_on_cached(void)
{
    /* Spec 13 "How to check it": with two idle workers, the second run of a
     * program must land on the worker that already has it. */
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4);
    worker_t *w2 = add_worker(4);
    w1->cpu_load = 50;                          /* first run goes to 1002 by CPU */
    w2->cpu_load = 10;
    uint32_t a = submit_bin("/x/hello", HASH_X, 1);
    tick(0);
    EQ(sched_job(a)->worker_id, 1002);
    CHECK(!out_stub_starts[0].has_binary);      /* full transfer */
    done(1002, a, RESULT_COMPLETED);

    w1->cpu_load = 10;                          /* now 1001 is NOT worse on CPU */
    w2->cpu_load = 40;                          /* and 1002 is worse */
    uint32_t b = submit_bin("/x/hello", HASH_X, 1);
    capture_begin();
    tick(1);
    const char *log = capture_end();
    EQ(sched_job(b)->worker_id, 1002);          /* cache beats CPU */
    CHECK(strstr(log, "binary cached vs not cached, both idle") != NULL);
    CHECK(out_stub_starts[1].has_binary);       /* cache hit */
}

static void test_idle_beats_cached(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4);
    add_worker(4);
    worker_add_hash(w1, HASH_X);
    make_busy(w1, 1);
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);

    capture_begin();
    tick(0);
    const char *log = capture_end();
    EQ(sched_job(j)->worker_id, 1002);
    CHECK(strstr(log, "(chosen over 1001: idle vs busy)") != NULL);
}

static void test_cached_between_busy(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4);
    worker_t *w2 = add_worker(4);
    make_busy(w1, 1);
    make_busy(w2, 1);
    worker_add_hash(w2, HASH_X);
    w2->cpu_load = 90;                          /* cached still wins over CPU */
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);

    capture_begin();
    tick(0);
    const char *log = capture_end();
    EQ(sched_job(j)->worker_id, 1002);
    CHECK(strstr(log, "binary cached vs not cached, both busy") != NULL);
}

static void test_cpu_exact_spec_line(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4);
    worker_t *w2 = add_worker(4);
    w1->cpu_load = 61;
    w2->cpu_load = 8;
    /* Burn ids 1-4 so the job under test is Job 5, as in the spec 4D example. */
    for (int i = 0; i < 4; i++) {
        uint32_t id = submit_bin("ls", "", 1);
        CHECK(core_job_set_state(sched_job(id), JOB_CANCELLED, CORE_NOLOG, NULL) == 0);
    }
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    EQ(j, 5);

    capture_begin();
    tick(0);
    const char *log = capture_end();
    CHECK(strstr(log, "Job 5 -> Worker 1002 (chosen over 1001: CPU 8% vs 61%)") != NULL);
}

static void test_fewer_jobs_then_id(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(8);
    worker_t *w2 = add_worker(8);
    make_busy(w1, 2);
    make_busy(w2, 1);
    w1->cpu_load = w2->cpu_load = 30;
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    capture_begin();
    tick(0);
    const char *log = capture_end();
    EQ(sched_job(j)->worker_id, 1002);
    CHECK(strstr(log, "(chosen over 1001: fewer jobs 1 vs 2)") != NULL);

    reset(ALGO_FIFO);
    add_worker(4);
    add_worker(4);
    j = submit_bin("/x/hello", HASH_X, 1);
    capture_begin();
    tick(0);
    log = capture_end();
    EQ(sched_job(j)->worker_id, 1001);
    CHECK(strstr(log, "(chosen over 1002: lower worker id, all else equal)") != NULL);
}

static void test_bare_skips_cached(void)
{
    reset(ALGO_FIFO);
    add_worker(4);
    worker_t *w2 = add_worker(4);
    worker_add_hash(w2, HASH_X);                /* irrelevant for a bare command */
    uint32_t j = submit_bin("ls", "", 1);
    capture_begin();
    tick(0);
    const char *log = capture_end();
    EQ(sched_job(j)->worker_id, 1001);
    CHECK(strstr(log, "lower worker id, all else equal") != NULL);
    CHECK(out_stub_starts[0].has_binary);       /* bare: nothing to send */
}

static void test_runner_up_is_second_best(void)
{
    /* Three workers: the reason must compare the winner with the SECOND best,
     * not with whichever came first in the list. */
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4);
    worker_t *w2 = add_worker(4);
    worker_t *w3 = add_worker(4);
    make_busy(w1, 1);                           /* 1001 busy */
    w2->cpu_load = 40;                          /* 1002 idle, CPU 40 */
    w3->cpu_load = 5;                           /* 1003 idle, CPU 5 -> winner */
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    capture_begin();
    tick(0);
    const char *log = capture_end();
    EQ(sched_job(j)->worker_id, 1003);
    CHECK(strstr(log, "(chosen over 1002: CPU 5% vs 40%)") != NULL);
}

static void test_hash_set(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4);
    CHECK(!worker_has_hash(w, HASH_X));
    CHECK(!worker_has_hash(w, ""));             /* empty hash never present */

    worker_add_hash(w, HASH_X);
    worker_add_hash(w, HASH_X);                 /* duplicate ignored */
    EQ(w->nhashes, 1);
    worker_add_hash(w, "");                     /* ignored */
    EQ(w->nhashes, 1);

    /* Grow past the initial capacity of 8. */
    char h[HASH_HEX_LEN + 1];
    for (int i = 0; i < 20; i++) {
        memset(h, 'a', HASH_HEX_LEN);
        h[HASH_HEX_LEN] = '\0';
        h[0] = (char)('b' + i);                 /* 20 distinct hashes */
        worker_add_hash(w, h);
    }
    EQ(w->nhashes, 21);
    CHECK(worker_has_hash(w, HASH_X));

    worker_remove_hash(w, HASH_X);
    CHECK(!worker_has_hash(w, HASH_X));
    EQ(w->nhashes, 20);
    worker_remove_hash(w, HASH_X);              /* absent: no-op */
    EQ(w->nhashes, 20);

    worker_clear_hashes(w);
    EQ(w->nhashes, 0);
    CHECK(w->hashes == NULL);
    worker_clear_hashes(w);                     /* twice: safe */
}

static void test_inventory_replaces(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4);
    worker_add_hash(w, HASH_X);
    worker_add_hash(w, HASH_Y);

    m_cache_inv_t inv;
    memset(&inv, 0, sizeof inv);
    inv.n = 1;
    strlcpy_osn(inv.hash[0], HASH_Z, sizeof inv.hash[0]);
    sched_worker_cache_inventory(w->id, &inv);
    CHECK(worker_has_hash(w, HASH_Z));
    CHECK(!worker_has_hash(w, HASH_X));
    CHECK(!worker_has_hash(w, HASH_Y));
    EQ(w->nhashes, 1);

    inv.n = 0;                                  /* empty cache folder */
    sched_worker_cache_inventory(w->id, &inv);
    EQ(w->nhashes, 0);

    core_worker_set_state(w, W_DEAD, "test");   /* DEAD: ignored */
    inv.n = 1;
    sched_worker_cache_inventory(w->id, &inv);
    EQ(w->nhashes, 0);
}

static void test_cache_miss(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4);
    worker_add_hash(w, HASH_X);                 /* stale belief */
    uint32_t j = submit_bin("/x/hello", HASH_X, 2);
    tick(0);
    EQ(out_stub_nstarts, 1);
    CHECK(out_stub_starts[0].has_binary);       /* we wrongly said "cached" */

    /* Miss 1: re-send, no attempt used. */
    sched_worker_cache_miss(w->id, j, HASH_X);
    EQ(out_stub_nstarts, 2);
    CHECK(!out_stub_starts[1].has_binary);      /* full transfer this time */
    EQ(sched_job(j)->attempt, 1);
    EQ(sched_job(j)->state, JOB_RUNNING);
    CHECK(worker_has_hash(w, HASH_X));          /* believed again after re-send */

    /* Miss 2: same. Miss 3: give up. */
    sched_worker_cache_miss(w->id, j, HASH_X);
    EQ(out_stub_nstarts, 3);
    sched_worker_cache_miss(w->id, j, HASH_X);
    EQ(out_stub_nstarts, 3);                    /* no 4th send */
    EQ(sched_job(j)->state, JOB_FAILED);
    EQ(sched_job(j)->attempt, 1);
    EQ(out_stub_nkills, 1);
    EQ(out_stub_kills[0].job_id, j);
    EQ(out_stub_kills[0].why, KILL_CANCEL);
    CHECK(out_stub_find_event("Job 1 FAILED. Reason: Binary could not be delivered (3 cache misses).") >= 0);
    CHECK(!worker_has_hash(w, HASH_X));
    EQ(w->free_cores, 2);                       /* still booked until W_JOB_DONE */

    done(w->id, j, RESULT_KILLED);
    EQ(w->free_cores, 4);
    EQ(sched_job(j)->state, JOB_FAILED);
}

static void test_stale_miss(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = add_worker(4);
    worker_t *w2 = add_worker(4);
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    tick(0);
    EQ(sched_job(j)->worker_id, 1001);
    worker_add_hash(w2, HASH_X);

    int starts = out_stub_nstarts;
    sched_worker_cache_miss(w2->id, j, HASH_X); /* w2 doesn't hold the job */
    CHECK(!worker_has_hash(w2, HASH_X));        /* belief still corrected */
    EQ(out_stub_nstarts, starts);               /* but nothing re-sent */
    CHECK(worker_has_hash(w1, HASH_X));
}

static void test_optimistic_add(void)
{
    reset(ALGO_FIFO);
    add_worker(4);
    submit_bin("/x/hello", HASH_X, 1);
    submit_bin("/x/hello", HASH_X, 1);
    tick(0);
    EQ(out_stub_nstarts, 2);
    CHECK(!out_stub_starts[0].has_binary);      /* first: full transfer */
    CHECK(out_stub_starts[1].has_binary);       /* second, same pass: "cached" */
}

static void test_miss_while_kill_pending(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4);
    worker_add_hash(w, HASH_X);
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    tick(0);
    char msg[256];
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);

    int starts = out_stub_nstarts;
    sched_worker_cache_miss(w->id, j, HASH_X);
    EQ(out_stub_nstarts, starts);               /* not re-sent */
    CHECK(!worker_has_hash(w, HASH_X));         /* belief still corrected */
    CHECK(sched_job(j)->kill_pending);          /* the kill still decides */
    EQ(sched_job(j)->kill_reason, KILL_MIGRATE);

    /* The miss was not counted: after the migration, 2 more misses still
     * re-send (a counted miss would make the 2nd one give up). */
    done(w->id, j, RESULT_KILLED);
    EQ(sched_job(j)->state, JOB_QUEUED);
    tick(1);
    sched_worker_cache_miss(w->id, j, HASH_X);
    sched_worker_cache_miss(w->id, j, HASH_X);
    EQ(sched_job(j)->state, JOB_RUNNING);
}

static void test_miss_count_per_placement(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4);
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    tick(0);
    sched_worker_cache_miss(w->id, j, HASH_X);
    sched_worker_cache_miss(w->id, j, HASH_X);   /* 2 misses here */
    char msg[256];
    EQ(sched_migrate(j, "legz", msg, sizeof msg), 0);
    done(w->id, j, RESULT_KILLED);
    tick(1);                                     /* placed again */
    EQ(sched_job(j)->state, JOB_RUNNING);
    sched_worker_cache_miss(w->id, j, HASH_X);
    sched_worker_cache_miss(w->id, j, HASH_X);   /* 2 more: fresh count */
    EQ(sched_job(j)->state, JOB_RUNNING);
    sched_worker_cache_miss(w->id, j, HASH_X);   /* 3rd of this placement */
    EQ(sched_job(j)->state, JOB_FAILED);
}

static void test_choose_direct_edges(void)
{
    reset(ALGO_FIFO);
    worker_t *w = add_worker(4);
    uint32_t j = submit_bin("/x/hello", HASH_X, 1);
    char why[64] = "junk";
    CHECK(choose_worker(sched_job(j), NULL, 0, why, sizeof why) == NULL);
    CHECK_EQ_STR(why, "");
    worker_t *one[1] = { w };
    CHECK(choose_worker(sched_job(j), one, 1, why, sizeof why) == w);
    CHECK_EQ_STR(why, "");
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_cached_wins_between_idle();
    test_second_run_lands_on_cached();
    test_idle_beats_cached();
    test_cached_between_busy();
    test_cpu_exact_spec_line();
    test_fewer_jobs_then_id();
    test_bare_skips_cached();
    test_runner_up_is_second_best();
    test_hash_set();
    test_inventory_replaces();
    test_cache_miss();
    test_stale_miss();
    test_optimistic_add();
    test_miss_while_kill_pending();
    test_miss_count_per_placement();
    test_choose_direct_edges();
    sched_init(ALGO_FIFO);
    return CHECK_SUMMARY();
}

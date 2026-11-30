/* test_core.c — B1 unit tests: tables, state machines, bounded queue,
 * resource accounting, heartbeat telemetry. Fake clock + out_stub, no sockets. */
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

/* Compare as int so the macro works whatever integer types we pass. */
#define EQ(a, b) CHECK_EQ_INT((int)(a), (int)(b))

/* ---------- fake clock ---------- */
static int64_t t_now;
static int64_t fake_now(void) { return t_now; }

/* ---------- silence stdout during bulk work (1024 log lines) ---------- */
static int t_saved_fd = -1;
static void quiet_begin(void)
{
    fflush(stdout);
    t_saved_fd = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); close(devnull); }
}
static void quiet_end(void)
{
    fflush(stdout);
    if (t_saved_fd >= 0) { dup2(t_saved_fd, STDOUT_FILENO); close(t_saved_fd); t_saved_fd = -1; }
}

/* ---------- helpers ---------- */
static void reset(sched_algo_t algo)
{
    t_now = 0;
    sched_test_set_clock(fake_now);
    sched_init(algo);
    out_stub_reset();
}

static job_spec_t mkspec(const char *path, uint32_t cores, uint32_t ram, uint32_t prio)
{
    job_spec_t s;
    memset(&s, 0, sizeof s);
    strlcpy_osn(s.path, path, sizeof s.path);
    s.cores = cores;
    s.ram_mb = ram;
    s.time_s = 10;
    s.prio = prio;
    return s;
}

static uint32_t submit(const char *user, uint32_t cores, uint32_t ram, uint32_t prio)
{
    job_spec_t s = mkspec("/tmp/osn_testbin/hello", cores, ram, prio);
    uint32_t id = 0;
    char err[256];
    submit_status_t st = sched_submit(&s, user, &id, err, sizeof err);
    return st == SUBMIT_OK ? id : 0;
}

static uint32_t submit_waiting(const char *user, uint32_t dep)
{
    job_spec_t s = mkspec("/tmp/osn_testbin/hello", 1, 64, 2);
    s.ndeps = 1;
    s.deps[0] = dep;
    uint32_t id = 0;
    char err[256];
    return sched_submit(&s, user, &id, err, sizeof err) == SUBMIT_OK ? id : 0;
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

/* Put a QUEUED job on a worker by hand (B2's pass does this for real). */
static void run_on(job_t *j, worker_t *w)
{
    CHECK(core_worker_add_job(w, j) == 0);
    CHECK(core_job_set_state(j, JOB_RUNNING, 0, NULL) == 0);
}

static bool queue_contains(uint32_t id)
{
    for (int i = 0; i < core_queue_count(); i++)
        if (core_queue_at(i) == id)
            return true;
    return false;
}

/* ====================================================================== */

static void test_ids(void)
{
    reset(ALGO_FIFO);
    EQ(sched_max_job_id(), 0);
    CHECK(sched_job(0) == NULL);
    CHECK(sched_job(1) == NULL);

    EQ(add_worker(4, 2048, 0), 1001);
    EQ(add_worker(4, 2048, 0), 1002);
    EQ(sched_worker_count(), 2);
    CHECK(sched_worker(1000) == NULL);
    CHECK(sched_worker(1003) == NULL);
    CHECK(sched_worker_at(0) == sched_worker(1001));
    CHECK(sched_worker_at(1) == sched_worker(1002));
    CHECK(sched_worker_at(2) == NULL);

    worker_t *w = sched_worker(1001);
    EQ(w->state, W_ALIVE);
    CHECK(w->conn_open);
    EQ(w->free_cores, 4);
    EQ(w->free_ram_mb, 2048);

    EQ(submit("lordz", 1, 64, 2), 1);
    EQ(submit("lordz", 1, 64, 2), 2);
    EQ(sched_max_job_id(), 2);
    CHECK(sched_job(3) == NULL);

    job_t *j = sched_job(1);
    EQ(j->state, JOB_QUEUED);
    EQ(j->attempt, 1);
    EQ(j->worker_id, -1);
    EQ(j->migrated_from, -1);
    EQ(j->pid, -1);
    CHECK_EQ_STR(j->user, "lordz");
    /* Creation is not a transition: Track A is not notified. */
    EQ(out_stub_nchanges, 0);
    EQ(sched_algo(), ALGO_FIFO);
}

static void test_validation(void)
{
    reset(ALGO_PRIORITY);
    char err[256];
    uint32_t id = 0;

    job_spec_t s = mkspec("/x/hello", 1, 64, 4);         /* prio out of range */
    EQ(sched_submit(&s, "lordz", &id, err, sizeof err), SUBMIT_INVALID);
    CHECK(err[0] != '\0');

    s = mkspec("/x/hello", 0, 64, 2);                    /* zero cores */
    EQ(sched_submit(&s, "lordz", &id, err, sizeof err), SUBMIT_INVALID);

    s = mkspec("", 1, 64, 2);                            /* no path */
    EQ(sched_submit(&s, "lordz", &id, err, sizeof err), SUBMIT_INVALID);

    s = mkspec("/x/dir/", 1, 64, 2);                     /* directory */
    EQ(sched_submit(&s, "lordz", &id, err, sizeof err), SUBMIT_INVALID);

    EQ(sched_max_job_id(), 0);                           /* rejects consume no id */
    EQ(core_admitted_count(), 0);
}

static void test_name_and_bare(void)
{
    reset(ALGO_FIFO);
    char err[256];
    uint32_t id = 0;

    job_spec_t s = mkspec("/a/b/hello", 1, 64, 2);
    strlcpy_osn(s.hash, "abcdef", sizeof s.hash);
    s.bin_size = 1234;
    EQ(sched_submit(&s, "kg", &id, err, sizeof err), SUBMIT_OK);
    job_t *j = sched_job(id);
    CHECK_EQ_STR(j->name, "hello");
    CHECK(!j->is_bare);
    CHECK_EQ_STR(j->hash, "abcdef");
    EQ(j->bin_size, 1234);

    s = mkspec("ls", 1, 64, 2);
    EQ(sched_submit(&s, "kg", &id, err, sizeof err), SUBMIT_OK);
    j = sched_job(id);
    CHECK_EQ_STR(j->name, "ls");
    CHECK(j->is_bare);
}

static void test_queue_cap(void)
{
    reset(ALGO_FIFO);
    int32_t wid = add_worker(4, 4096, 0);

    quiet_begin();
    int ok = 0;
    for (int i = 0; i < QUEUE_CAPACITY; i++)
        if (submit("mdot", 1, 64, 2) != 0)
            ok++;
    quiet_end();
    EQ(ok, QUEUE_CAPACITY);
    EQ(core_admitted_count(), QUEUE_CAPACITY);
    EQ(core_queue_count(), QUEUE_CAPACITY);

    /* 1025th: refused immediately, no job created. */
    char err[256];
    uint32_t id = 0;
    job_spec_t s = mkspec("/x/hello", 1, 64, 2);
    EQ(sched_submit(&s, "kaush", &id, err, sizeof err), SUBMIT_QUEUE_FULL);
    EQ(sched_max_job_id(), QUEUE_CAPACITY);
    CHECK(strstr(err, "Queue is full") != NULL);

    /* Start job 1 by hand: 1023 admitted, so one more submit fits. */
    job_t *j1 = sched_job(1);
    run_on(j1, sched_worker(wid));
    EQ(core_admitted_count(), QUEUE_CAPACITY - 1);
    CHECK(!queue_contains(1));
    CHECK(submit("kaush", 1, 64, 2) != 0);
    EQ(core_admitted_count(), QUEUE_CAPACITY);

    /* A re-queue WITHOUT the force flag above the cap is a bug: refused. */
    EQ(core_job_set_state(j1, JOB_QUEUED, 0, NULL), -1);
    EQ(j1->state, JOB_RUNNING);

    /* A scheduler re-queue (rescue/migrate/preempt) is never dropped. */
    EQ(core_job_set_state(j1, JOB_QUEUED, CORE_FORCE_QUEUE, "test requeue"), 0);
    EQ(j1->state, JOB_QUEUED);
    EQ(core_admitted_count(), QUEUE_CAPACITY + 1);
    CHECK(queue_contains(1));
}

static void test_waiting(void)
{
    reset(ALGO_FIFO);
    uint32_t a = submit("lordz", 1, 64, 2);
    uint32_t w1 = submit_waiting("lordz", a);
    uint32_t w2 = submit_waiting("lordz", a);

    EQ(sched_job(w1)->state, JOB_WAITING);
    EQ(core_admitted_count(), 3);          /* WAITING counts against the cap */
    EQ(core_queue_count(), 1);             /* but is NOT in the queue list */
    CHECK(!queue_contains(w1));

    EQ(sched_release_waiting(w1), 0);
    EQ(sched_job(w1)->state, JOB_QUEUED);
    CHECK(queue_contains(w1));
    EQ(core_admitted_count(), 3);          /* WAITING -> QUEUED: no change */
    CHECK(out_stub_find_change(w1, JOB_WAITING, JOB_QUEUED) >= 0);

    EQ(sched_cancel_waiting(w2, "dependency Job 1 FAILED"), 0);
    EQ(sched_job(w2)->state, JOB_CANCELLED);
    EQ(core_admitted_count(), 2);
    CHECK(sched_job(w2)->end_ms == t_now);

    /* Only WAITING jobs can be released / cancelled through these hooks. */
    EQ(sched_release_waiting(w1), -1);     /* already QUEUED */
    EQ(sched_cancel_waiting(w2, "x"), -1); /* already CANCELLED */
    EQ(sched_release_waiting(999), -1);    /* unknown */
}

static void test_release_at_full_cap(void)
{
    reset(ALGO_FIFO);
    quiet_begin();
    uint32_t dep = submit("lordz", 1, 64, 2);
    uint32_t wjob = submit_waiting("lordz", dep);
    for (int i = 2; i < QUEUE_CAPACITY; i++)
        submit("mdot", 1, 64, 2);
    quiet_end();
    EQ(core_admitted_count(), QUEUE_CAPACITY);

    /* Releasing a WAITING job at a full queue must still work: it was
     * already counted when it was submitted. */
    EQ(sched_release_waiting(wjob), 0);
    EQ(sched_job(wjob)->state, JOB_QUEUED);
    EQ(core_admitted_count(), QUEUE_CAPACITY);
}

static void test_job_transitions(void)
{
    reset(ALGO_FIFO);
    int32_t wid = add_worker(4, 2048, 0);
    worker_t *w = sched_worker(wid);
    uint32_t id = submit("lordz", 1, 64, 2);
    job_t *j = sched_job(id);

    t_now = 500;
    run_on(j, w);
    CHECK(out_stub_find_change(id, JOB_QUEUED, JOB_RUNNING) >= 0);

    t_now = 900;
    EQ(core_job_set_state(j, JOB_COMPLETED, 0, NULL), 0);
    EQ(j->end_ms, 900);
    CHECK(out_stub_find_change(id, JOB_RUNNING, JOB_COMPLETED) >= 0);

    /* Terminal: every move out is illegal, state and notifications unchanged. */
    int changes = out_stub_nchanges;
    EQ(core_job_set_state(j, JOB_RUNNING, 0, NULL), -1);
    EQ(core_job_set_state(j, JOB_QUEUED, CORE_FORCE_QUEUE, NULL), -1);
    EQ(j->state, JOB_COMPLETED);
    EQ(out_stub_nchanges, changes);

    /* Other illegal moves. */
    uint32_t q = submit("lordz", 1, 64, 2);
    EQ(core_job_set_state(sched_job(q), JOB_COMPLETED, 0, NULL), -1);  /* QUEUED -> COMPLETED */
    EQ(core_job_set_state(sched_job(q), JOB_LOST, 0, NULL), -1);       /* QUEUED -> LOST */
    EQ(core_job_set_state(sched_job(q), JOB_QUEUED, 0, NULL), -1);     /* self-loop */

    /* RUNNING -> LOST -> QUEUED (rescue path) and LOST -> FAILED_PERMANENT. */
    uint32_t r = submit("lordz", 1, 64, 2);
    job_t *jr = sched_job(r);
    run_on(jr, w);
    EQ(core_worker_remove_job(w, jr), 0);   /* fault.c unbooks before LOST */
    EQ(core_job_set_state(jr, JOB_LOST, CORE_NOLOG, NULL), 0);
    t_now = 1500;
    EQ(core_job_set_state(jr, JOB_QUEUED, CORE_NOLOG | CORE_FORCE_QUEUE, NULL), 0);
    EQ(jr->queued_since_ms, 1500);          /* aging restarts on re-entry */
    EQ(jr->eff_prio, jr->spec.prio);
    EQ(jr->attempt, 1);                     /* core never touches attempts */

    /* eff_prio is reset to spec.prio on every entry to QUEUED. */
    jr->eff_prio = 1;
    run_on(jr, w);
    EQ(core_worker_remove_job(w, jr), 0);
    EQ(core_job_set_state(jr, JOB_QUEUED, CORE_FORCE_QUEUE, NULL), 0);
    EQ(jr->eff_prio, 2);
}

static void test_worker_transitions(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(2, 1024, 0));

    EQ(core_worker_set_state(w, W_SUSPECTED, "1 missed heartbeat"), 0);
    EQ(core_worker_set_state(w, W_ALIVE, "heartbeat received"), 0);
    EQ(core_worker_set_state(w, W_DRAINING, "drain requested on worker"), 0);
    EQ(core_worker_set_state(w, W_ALIVE, NULL), -1);   /* no way back from draining */
    EQ(core_worker_set_state(w, W_GONE, "drained and disconnected"), 0);
    EQ(core_worker_set_state(w, W_ALIVE, NULL), -1);   /* GONE is final */
    EQ(w->state, W_GONE);

    worker_t *w2 = sched_worker(add_worker(2, 1024, 0));
    EQ(core_worker_set_state(w2, W_DEAD, "3 missed heartbeats"), 0);
    EQ(core_worker_set_state(w2, W_ALIVE, NULL), -1);  /* DEAD is final */
    EQ(core_worker_set_state(w2, W_DRAINING, NULL), -1);
}

static void test_resources(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(4, 2048, 1));

    job_spec_t s = mkspec("/x/gpujob", 2, 512, 2);
    s.gpus = 1;
    uint32_t id = 0;
    char err[256];
    EQ(sched_submit(&s, "lordz", &id, err, sizeof err), SUBMIT_OK);
    job_t *j = sched_job(id);

    EQ(core_worker_add_job(w, j), 0);
    EQ(w->free_cores, 2);
    EQ(w->free_ram_mb, 1536);
    EQ(w->free_gpus, 0);
    EQ(w->njobs, 1);
    EQ(j->worker_id, w->id);
    CHECK(core_worker_has_job(w, id));
    EQ(core_worker_add_job(w, j), -1);      /* booking twice is refused */

    /* Not enough GPUs left: refused, nothing changes. */
    uint32_t id2 = 0;
    EQ(sched_submit(&s, "lordz", &id2, err, sizeof err), SUBMIT_OK);
    EQ(core_worker_add_job(w, sched_job(id2)), -1);
    EQ(w->free_cores, 2);
    EQ(w->njobs, 1);

    EQ(core_worker_remove_job(w, j), 0);
    EQ(w->free_cores, 4);
    EQ(w->free_ram_mb, 2048);
    EQ(w->free_gpus, 1);
    EQ(w->njobs, 0);
    CHECK(!core_worker_has_job(w, id));
    EQ(core_worker_remove_job(w, j), -1);   /* not there any more */
    EQ(w->free_cores, 4);                   /* and no double give-back */
}

static void test_users_of_worker(void)
{
    reset(ALGO_FIFO);
    worker_t *w = sched_worker(add_worker(8, 4096, 0));
    uint32_t a = submit("lordz", 1, 64, 2);
    uint32_t b = submit("mdot", 1, 64, 2);
    uint32_t c = submit("lordz", 1, 64, 2);
    run_on(sched_job(a), w);
    run_on(sched_job(b), w);
    run_on(sched_job(c), w);

    char users[8][USERNAME_MAX];
    EQ(core_users_of_worker(w, users, 8), 2);
    CHECK_EQ_STR(users[0], "lordz");
    CHECK_EQ_STR(users[1], "mdot");
}

static void test_heartbeat(void)
{
    reset(ALGO_FIFO);
    worker_t *w1 = sched_worker(add_worker(4, 2048, 0));
    worker_t *w2 = sched_worker(add_worker(4, 2048, 0));
    uint32_t a = submit("lordz", 1, 64, 2);
    uint32_t b = submit("lordz", 1, 64, 2);
    run_on(sched_job(a), w1);
    run_on(sched_job(b), w2);

    m_heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    hb.cpu_load = 250;                      /* must be capped at 100 */
    hb.njobs = 1;
    hb.ntel = 2;
    hb.tel[0].job_id = a;
    hb.tel[0].t.rss_kb = 4000;
    hb.tel[0].t.peak_rss_kb = 3000;         /* peak = max(peak, rss) */
    hb.tel[0].t.minflt = 142;
    hb.tel[0].t.cpu_ms = 2100;
    hb.tel[1].job_id = b;                   /* b is on w2, not w1: ignored */
    hb.tel[1].t.rss_kb = 9999;

    t_now = 1234;
    sched_worker_heartbeat(w1->id, &hb);
    EQ(w1->cpu_load, 100);
    EQ(w1->last_hb_ms, 1234);
    EQ(w1->missed, 0);
    EQ(sched_job(a)->tel.rss_kb, 4000);
    EQ(sched_job(a)->tel.peak_rss_kb, 4000);
    EQ(sched_job(a)->tel.minflt, 142);
    EQ(sched_job(a)->tel.cpu_ms, 2100);
    EQ(sched_job(b)->tel.rss_kb, 0);

    /* Peak never goes down when RSS shrinks. */
    hb.ntel = 1;
    hb.tel[0].t.rss_kb = 1000;
    hb.tel[0].t.peak_rss_kb = 0;
    sched_worker_heartbeat(w1->id, &hb);
    EQ(sched_job(a)->tel.rss_kb, 1000);
    EQ(sched_job(a)->tel.peak_rss_kb, 4000);

    /* A DEAD worker's heartbeat is ignored entirely. */
    core_worker_set_state(w2, W_DEAD, "test");
    hb.cpu_load = 42;
    t_now = 5000;
    sched_worker_heartbeat(w2->id, &hb);
    EQ(w2->cpu_load, 0);
    CHECK(w2->last_hb_ms != 5000);

    sched_worker_heartbeat(4242, &hb);      /* unknown worker: no crash */
}

static void test_pass_trigger(void)
{
    reset(ALGO_FIFO);
    CHECK(!pass_due(0));                    /* nothing happened yet */
    submit("lordz", 1, 64, 2);
    CHECK(pass_due(0));                     /* submit is a trigger */
    sched_tick(0);                          /* runs (placeholder) pass */
    CHECK(!pass_due(500));
    CHECK(pass_due(1000));                  /* at least once per second */
    sched_tick(1000);
    CHECK(!pass_due(1500));
    add_worker(2, 1024, 0);
    CHECK(pass_due(1500));                  /* new worker is a trigger */
}

static void test_reinit(void)
{
    /* sched_init twice must fully reset (and free) the tables. */
    reset(ALGO_PRIORITY);
    add_worker(2, 1024, 0);
    submit("lordz", 1, 64, 2);
    reset(ALGO_FIFO);
    EQ(sched_worker_count(), 0);
    EQ(sched_max_job_id(), 0);
    EQ(core_queue_count(), 0);
    EQ(core_admitted_count(), 0);
    EQ(add_worker(2, 1024, 0), 1001);
    EQ(submit("lordz", 1, 64, 2), 1);
}

int main(void)
{
    log_set_component("SCHEDULER");
    test_ids();
    test_validation();
    test_name_and_bare();
    test_queue_cap();
    test_waiting();
    test_release_at_full_cap();
    test_job_transitions();
    test_worker_transitions();
    test_resources();
    test_users_of_worker();
    test_heartbeat();
    test_pass_trigger();
    test_reinit();
    sched_init(ALGO_FIFO);   /* free everything before exit (clean leak reports) */
    return CHECK_SUMMARY();
}

/* btest.h — shared helpers for Track B unit tests (B4 onwards).
 * Header-only, static functions: include it from exactly one test .c file
 * (each test is its own program). */
#ifndef OSN_BTEST_H
#define OSN_BTEST_H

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
static inline int64_t bt_fake_now(void) { return t_now; }

/* ---------- capture stdout to check exact log lines ---------- */
static char  t_cap[1 << 16];
static int   t_cap_saved = -1;
static FILE *t_cap_f;

static inline void capture_begin(void)
{
    fflush(stdout);
    t_cap_f = tmpfile();
    if (t_cap_f == NULL)
        return;
    t_cap_saved = dup(STDOUT_FILENO);
    dup2(fileno(t_cap_f), STDOUT_FILENO);
}

static inline const char *capture_end(void)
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

/* ---------- tables ---------- */
static inline void reset(sched_algo_t algo)
{
    t_now = 0;
    sched_test_set_clock(bt_fake_now);
    sched_init(algo);
    out_stub_reset();
}

/* Every live worker sends a heartbeat now (keeps B4 timeouts quiet). */
static inline void all_heartbeat(void)
{
    for (int i = 0; i < sched_worker_count(); i++) {
        worker_t *w = sched_worker_at(i);
        if (w->state != W_DEAD && w->state != W_GONE)
            w->last_hb_ms = t_now;
    }
}

/* Advance the clock to t and run sched_tick, forcing a pass. If hb is true,
 * every live worker is treated as having just heartbeated. */
static inline void tick_at(int64_t t, bool hb)
{
    t_now = t;
    if (hb)
        all_heartbeat();
    pass_request();
    sched_tick(t);
}

static inline worker_t *add_worker(uint32_t cores, uint32_t ram, uint32_t gpus)
{
    m_register_t r;
    memset(&r, 0, sizeof r);
    r.cores = cores;
    r.ram_mb = ram;
    r.gpus = gpus;
    strlcpy_osn(r.hostname, "testhost", sizeof r.hostname);
    return sched_worker(sched_worker_register(-1, &r));
}

/* A real heartbeat through the API (exercises fault_on_heartbeat). */
static inline void heartbeat(worker_t *w)
{
    m_heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    sched_worker_heartbeat(w->id, &hb);
}

typedef struct {
    const char *user, *path;
    uint32_t cores, ram, prio, gpus;
    bool preemptible;
} bt_job_t;

static inline uint32_t submit_job(bt_job_t s)
{
    job_spec_t sp;
    memset(&sp, 0, sizeof sp);
    strlcpy_osn(sp.path, s.path ? s.path : "/tmp/osn_testbin/hello", sizeof sp.path);
    sp.cores = s.cores ? s.cores : 1;
    sp.ram_mb = s.ram ? s.ram : 64;
    sp.time_s = 60;
    sp.prio = s.prio ? s.prio : 2;
    sp.gpus = s.gpus;
    sp.preemptible = s.preemptible;
    uint32_t id = 0;
    char err[256];
    return sched_submit(&sp, s.user ? s.user : "lordz", &id, err, sizeof err) == SUBMIT_OK ? id : 0;
}

static inline void report_done(int32_t wid, uint32_t job_id, job_result_t result, end_reason_t why)
{
    m_job_done_t d;
    memset(&d, 0, sizeof d);
    d.job_id = job_id;
    d.result = (uint8_t)result;
    d.end_reason = (uint8_t)why;
    strlcpy_osn(d.diagnosis, result == RESULT_COMPLETED ? "exit code 0" : "Killed", sizeof d.diagnosis);
    sched_job_done(wid, &d);
}

static inline job_state_t st(uint32_t id) { return sched_job(id)->state; }

#endif /* OSN_BTEST_H */

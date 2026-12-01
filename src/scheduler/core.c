/* core.c — Track B core: job and worker tables, both state machines, the queue.
 *
 * CONCURRENCY (spec 4A): "thread-safe by confinement".
 *   The scheduler is one thread running poll() (Track A's server.c). That thread
 *   is the ONLY caller of every sched_* function, so the job table, worker table
 *   and queue are never touched concurrently and need no locks. Nothing in
 *   Track B blocks: no I/O, no sleeps, just in-memory work, so a status/nodes
 *   request is never stuck behind a scheduling decision.
 *
 * THE QUEUE (spec 4A): bounded at QUEUE_CAPACITY (1024) jobs QUEUED or WAITING
 *   for client submissions. A full queue makes sched_submit return
 *   SUBMIT_QUEUE_FULL immediately: it never blocks and never drops silently.
 *   Jobs the scheduler re-queues itself (rescue, migrate, preempt) were already
 *   accepted, so they bypass the cap (CORE_FORCE_QUEUE) and are never dropped.
 */
#include <stdlib.h>
#include <string.h>

#include "core.h"
#include "pass.h"
#include "fault.h"
#include "quota.h"
#include "preempt.h"
#include "choose.h"
#include "names.h"
#include "log.h"
#include "util.h"

/* ======================================================================
 * Clock
 * ====================================================================== */
static int64_t (*g_clock)(void) = NULL;   /* NULL = real monotonic clock */

int64_t core_now(void) { return g_clock ? g_clock() : now_ms(); }
void sched_test_set_clock(int64_t (*fn)(void)) { g_clock = fn; }

/* ======================================================================
 * Tables
 * ====================================================================== */
static sched_algo_t g_algo = ALGO_FIFO;

/* Indexed directly by job id (slot 0 unused): sched_job() is O(1).
 * Ids are sequential from FIRST_JOB_ID and never reused, so finished jobs keep
 * their slot and `status <id>` works after the job ends. */
static job_t    g_jobs[MAX_JOBS + 1];
static uint32_t g_max_job_id;

/* In registration order: worker id = FIRST_WORKER_ID + index, so sched_worker()
 * is O(1) and sched_worker_at() is already ascending by id. Ids never reused:
 * a worker that reconnects registers as a new worker (spec 2B). */
static worker_t g_workers[MAX_WORKERS];
static int      g_nworkers;

/* Ids of QUEUED jobs in insertion order. Growable because forced re-queues
 * may push it past QUEUE_CAPACITY. The pass sorts its own copy each time. */
static uint32_t *g_queue;
static int       g_qlen, g_qcap;

/* Jobs in QUEUED or WAITING: the number the 1024 cap is checked against. */
static int g_admitted;

void sched_init(sched_algo_t algo)
{
    /* Free heap memory owned by the old tables first, so tests can call
     * sched_init() repeatedly without leaking. */
    for (uint32_t id = FIRST_JOB_ID; id <= g_max_job_id; id++)
        free(g_jobs[id].ckpt);
    for (int i = 0; i < g_nworkers; i++)
        free(g_workers[i].hashes);
    free(g_queue);

    memset(g_jobs, 0, sizeof g_jobs);
    memset(g_workers, 0, sizeof g_workers);
    g_max_job_id = 0;
    g_nworkers = 0;
    g_queue = NULL;
    g_qlen = g_qcap = 0;
    g_admitted = 0;
    g_algo = algo;

    /* Modules with static state of their own. */
    pass_reset();
    choose_reset();
    quota_reset();
}

sched_algo_t sched_algo(void) { return g_algo; }

job_t *sched_job(uint32_t job_id)
{
    if (job_id < FIRST_JOB_ID || job_id > g_max_job_id || !g_jobs[job_id].used)
        return NULL;
    return &g_jobs[job_id];
}

uint32_t sched_max_job_id(void) { return g_max_job_id; }

worker_t *sched_worker(int32_t wid)
{
    int64_t idx = (int64_t)wid - FIRST_WORKER_ID;
    if (idx < 0 || idx >= g_nworkers)
        return NULL;
    return &g_workers[idx];
}

int sched_worker_count(void) { return g_nworkers; }

worker_t *sched_worker_at(int idx)
{
    if (idx < 0 || idx >= g_nworkers)
        return NULL;
    return &g_workers[idx];
}

/* ======================================================================
 * Queue list
 * ====================================================================== */
static void queue_push(uint32_t id)
{
    if (g_qlen == g_qcap) {
        g_qcap = g_qcap ? g_qcap * 2 : 64;
        g_queue = xrealloc(g_queue, (size_t)g_qcap * sizeof *g_queue);
    }
    g_queue[g_qlen++] = id;
}

static void queue_remove(uint32_t id)
{
    for (int i = 0; i < g_qlen; i++) {
        if (g_queue[i] == id) {
            /* Shift the tail down by one to keep insertion order. */
            memmove(&g_queue[i], &g_queue[i + 1],
                    (size_t)(g_qlen - i - 1) * sizeof *g_queue);
            g_qlen--;
            return;
        }
    }
    log_line("BUG: Job %u left QUEUED but was not in the queue list", id);
}

int core_queue_count(void) { return g_qlen; }

uint32_t core_queue_at(int i)
{
    return (i >= 0 && i < g_qlen) ? g_queue[i] : 0;
}

int core_admitted_count(void) { return g_admitted; }

/* ======================================================================
 * Job state machine
 * ====================================================================== */
#define NJOB_STATES    (JOB_FAILED_PERMANENT + 1)
#define NWORKER_STATES (W_GONE + 1)

/* Legal job transitions (spec §1 "The Job State Machine"). Row = from, col = to.
 * Who triggers each one:
 *   WAITING -> QUEUED            all deps COMPLETED       (Track A deps.c, sched_release_waiting)
 *   WAITING -> CANCELLED         user cancel / dep failed (control.c, sched_cancel_waiting)
 *   QUEUED  -> RUNNING           the scheduling pass      (pass.c)
 *   QUEUED  -> CANCELLED         user cancel              (control.c)
 *   RUNNING -> COMPLETED/FAILED  worker's W_JOB_DONE      (pass.c)
 *   RUNNING -> CANCELLED         user cancel, kill sent   (control.c)
 *   RUNNING -> LOST              its worker went DEAD     (fault.c)
 *   RUNNING -> QUEUED            preempt / migrate done   (preempt.c, control.c), no attempt used
 *   LOST    -> QUEUED            retry left               (fault.c)
 *   LOST    -> FAILED_PERMANENT  retry limit reached      (fault.c)
 *   LOST    -> CANCELLED         defensive (LOST is transient)
 * Terminal states (COMPLETED, FAILED, CANCELLED, FAILED_PERMANENT) have empty rows. */
static const bool job_allowed[NJOB_STATES][NJOB_STATES] = {
    [JOB_WAITING] = { [JOB_QUEUED] = true, [JOB_CANCELLED] = true },
    [JOB_QUEUED]  = { [JOB_RUNNING] = true, [JOB_CANCELLED] = true },
    [JOB_RUNNING] = { [JOB_COMPLETED] = true, [JOB_FAILED] = true,
                      [JOB_CANCELLED] = true, [JOB_LOST] = true,
                      [JOB_QUEUED] = true },
    [JOB_LOST]    = { [JOB_QUEUED] = true, [JOB_FAILED_PERMANENT] = true,
                      [JOB_CANCELLED] = true },
};

/* Does a job in state s count against the 1024 cap? */
static int in_admitted(job_state_t s)
{
    return s == JOB_QUEUED || s == JOB_WAITING;
}

int core_job_set_state(job_t *j, job_state_t to, int flags, const char *reason)
{
    if (j == NULL || !j->used)
        return -1;

    job_state_t from = j->state;

    if ((unsigned)to >= NJOB_STATES) {
        log_line("BUG: illegal transition Job %u %s -> <invalid %d>",
                 j->id, job_state_name(from), (int)to);
        return -1;
    }
    if (!job_allowed[from][to]) {
        log_line("BUG: illegal transition Job %u %s -> %s",
                 j->id, job_state_name(from), job_state_name(to));
        return -1;
    }

    /* Cap guard. The cap itself is enforced in sched_submit; here we only catch
     * a re-queue that would ADD an admitted job above the cap without the force
     * flag (a programming error: every scheduler re-queue must pass it).
     * WAITING -> QUEUED is excluded on purpose: that job is already counted,
     * so releasing it never changes admitted_count and must never be refused. */
    if (to == JOB_QUEUED && !in_admitted(from) && !(flags & CORE_FORCE_QUEUE) &&
        g_admitted >= QUEUE_CAPACITY) {
        log_line("BUG: requeue of Job %u would exceed queue capacity", j->id);
        return -1;
    }

    /* 1. Apply the WHOLE change before calling anyone else. Track A's
     *    out_job_state_changed may call sched_release_waiting /
     *    sched_cancel_waiting on OTHER jobs (dependency cascade), so the tables
     *    must already be consistent when it runs. */
    j->state = to;

    if (from == JOB_QUEUED)
        queue_remove(j->id);
    if (to == JOB_QUEUED) {
        j->queued_since_ms = core_now();   /* aging restarts on every (re)entry */
        j->eff_prio = j->spec.prio;
        queue_push(j->id);
    }

    /* Delta update: +1 entering {QUEUED, WAITING}, -1 leaving, 0 moving inside. */
    g_admitted += in_admitted(to) - in_admitted(from);

    if (job_state_is_terminal(to)) {
        j->end_ms = core_now();
        /* A final job never runs again, so its checkpoint bytes are dead
         * weight (up to CKPT_MAX_BYTES per job, for every finished job).
         * Free them, but keep ckpt_seq and ckpt_ms so `status` can still show
         * which checkpoint it reached. LOST is not terminal: a rescued job
         * keeps its checkpoint. */
        free(j->ckpt);
        j->ckpt = NULL;
        j->ckpt_len = 0;
    }

    /* Note: this function never touches worker job lists. A job's resources are
     * freed only when the worker confirms with W_JOB_DONE (decision 11), so a
     * core is never double-booked while the old process is still dying. */

    /* 2. Log. */
    if (!(flags & CORE_NOLOG)) {
        if (reason != NULL)
            log_line("Job %u %s -> %s (%s)", j->id,
                     job_state_name(from), job_state_name(to), reason);
        else
            log_line("Job %u %s -> %s", j->id,
                     job_state_name(from), job_state_name(to));
    }

    /* 3. Notify: Track B hooks first, then Track A. */
    quota_on_job_state(j, from, to);
    preempt_on_job_state(j, from, to);
    out_job_state_changed(j, from, to);
    return 0;
}

/* ======================================================================
 * Worker state machine
 * ====================================================================== */
/* Legal worker transitions (spec §1 "The Worker State Machine", §4C, §9):
 *   ALIVE     -> SUSPECTED  1 missed heartbeat          (fault.c)
 *   SUSPECTED -> ALIVE      heartbeat arrived           (fault.c)
 *   ALIVE/SUSPECTED -> DEAD 3 missed heartbeats         (fault.c)
 *   ALIVE/SUSPECTED -> DRAINING  drain / Ctrl+C         (fault.c)
 *   DRAINING  -> DEAD       went silent while draining  (fault.c): a real failure
 *   DRAINING  -> GONE       finished and left cleanly   (fault.c): nothing rescued
 * DEAD and GONE are final: a returning machine registers as a NEW worker id. */
static const bool worker_allowed[NWORKER_STATES][NWORKER_STATES] = {
    [W_ALIVE]     = { [W_SUSPECTED] = true, [W_DEAD] = true, [W_DRAINING] = true },
    [W_SUSPECTED] = { [W_ALIVE] = true, [W_DEAD] = true, [W_DRAINING] = true },
    [W_DRAINING]  = { [W_DEAD] = true, [W_GONE] = true },
};

int core_worker_set_state(worker_t *w, worker_state_t to, const char *reason)
{
    if (w == NULL || !w->used)
        return -1;

    worker_state_t from = w->state;

    if ((unsigned)to >= NWORKER_STATES) {
        log_line("BUG: illegal transition Worker %d %s -> <invalid %d>",
                 w->id, worker_state_name(from), (int)to);
        return -1;
    }
    if (!worker_allowed[from][to]) {
        log_line("BUG: illegal transition Worker %d %s -> %s",
                 w->id, worker_state_name(from), worker_state_name(to));
        return -1;
    }

    w->state = to;

    /* A worker that is DRAINING, GONE or DEAD never takes a new job again, so
     * a preemption reservation on it can never be used. Clearing it here, the
     * single point every worker transition passes through, covers drain,
     * clean exit and death alike; otherwise the priority-1 job would wait
     * forever for a worker that will not take it. */
    if (to == W_DRAINING || to == W_GONE || to == W_DEAD)
        w->reserved_for_job = 0;

    if (reason != NULL)
        log_line("Worker %d %s -> %s (%s)", w->id,
                 worker_state_name(from), worker_state_name(to), reason);
    else
        log_line("Worker %d %s -> %s", w->id,
                 worker_state_name(from), worker_state_name(to));
    return 0;
}

/* ======================================================================
 * Per-worker job lists
 * ====================================================================== */
bool core_worker_has_job(const worker_t *w, uint32_t job_id)
{
    if (w == NULL)
        return false;
    for (uint32_t i = 0; i < w->njobs; i++)
        if (w->jobs[i] == job_id)
            return true;
    return false;
}

int core_worker_add_job(worker_t *w, job_t *j)
{
    if (w == NULL || j == NULL)
        return -1;
    /* The pass only calls this after checking free resources; failing here
     * means a bug, and refusing keeps the uint32 free_* counters from wrapping. */
    if (w->njobs >= MAX_JOBS_PER_WORKER ||
        w->free_cores < j->spec.cores ||
        w->free_ram_mb < j->spec.ram_mb ||
        w->free_gpus < j->spec.gpus ||
        core_worker_has_job(w, j->id)) {
        log_line("BUG: cannot book Job %u on Worker %d", j->id, w->id);
        return -1;
    }

    /* Reserve NOW, at placement time, not when W_JOB_STARTED arrives: otherwise
     * a second job in the same pass could be placed on the same free cores. */
    w->free_cores  -= j->spec.cores;
    w->free_ram_mb -= j->spec.ram_mb;
    w->free_gpus   -= j->spec.gpus;
    w->jobs[w->njobs++] = j->id;
    j->worker_id = w->id;
    return 0;
}

/* Add back without exceeding the advertised capacity (defensive). */
static uint32_t give_back(uint32_t free_now, uint32_t amount, uint32_t cap)
{
    uint64_t v = (uint64_t)free_now + amount;
    return v > cap ? cap : (uint32_t)v;
}

int core_worker_remove_job(worker_t *w, job_t *j)
{
    if (w == NULL || j == NULL)
        return -1;

    for (uint32_t i = 0; i < w->njobs; i++) {
        if (w->jobs[i] != j->id)
            continue;
        memmove(&w->jobs[i], &w->jobs[i + 1],
                (size_t)(w->njobs - i - 1) * sizeof w->jobs[0]);
        w->njobs--;
        w->free_cores  = give_back(w->free_cores,  j->spec.cores,  w->cores);
        w->free_ram_mb = give_back(w->free_ram_mb, j->spec.ram_mb, w->ram_mb);
        w->free_gpus   = give_back(w->free_gpus,   j->spec.gpus,   w->gpus);
        /* job->worker_id is left as the last worker that ran it (useful for
         * `status` of a finished job). Callers that re-queue reset it.
         * core_worker_has_job() is the authority on who holds the job now. */
        return 0;
    }
    log_line("BUG: Job %u is not booked on Worker %d", j->id, w->id);
    return -1;
}

int core_users_of_worker(const worker_t *w, char users[][USERNAME_MAX], int max)
{
    int n = 0;
    if (w == NULL)
        return 0;
    for (uint32_t i = 0; i < w->njobs && n < max; i++) {
        const job_t *j = sched_job(w->jobs[i]);
        if (j == NULL)
            continue;
        bool seen = false;
        for (int k = 0; k < n; k++)
            if (strcmp(users[k], j->user) == 0) { seen = true; break; }
        if (!seen)
            strlcpy_osn(users[n++], j->user, USERNAME_MAX);
    }
    return n;
}

/* ======================================================================
 * sched_* entry points owned by core.c
 * ====================================================================== */
int32_t sched_worker_register(int conn_id, const m_register_t *reg)
{
    if (reg == NULL)
        return -1;
    if (g_nworkers >= MAX_WORKERS) {
        log_line("Worker registration refused: worker table full (%d)", MAX_WORKERS);
        return -1;
    }

    worker_t *w = &g_workers[g_nworkers];
    memset(w, 0, sizeof *w);
    w->used = true;
    w->id = FIRST_WORKER_ID + g_nworkers;
    g_nworkers++;

    w->conn_id = conn_id;
    w->conn_open = true;
    w->state = W_ALIVE;
    strlcpy_osn(w->hostname, reg->hostname, sizeof w->hostname);
    w->cores = reg->cores;               /* already clamped by the worker (spec 2B) */
    w->ram_mb = reg->ram_mb;
    w->gpus = reg->gpus;
    w->free_cores = reg->cores;
    w->free_ram_mb = reg->ram_mb;
    w->free_gpus = reg->gpus;
    w->cpu_load = 0;
    w->njobs = 0;
    w->missed = 0;
    w->last_hb_ms = core_now();          /* registration counts as a sign of life */
    w->reserved_for_job = 0;
    w->nhashes = w->hashes_cap = 0;      /* inventory arrives in W_CACHE_INV */
    w->hashes = NULL;

    pass_request();                      /* spec 4A: a new worker is a trigger */
    return w->id;
}

void sched_worker_heartbeat(int32_t wid, const m_heartbeat_t *hb)
{
    worker_t *w = sched_worker(wid);
    /* DEAD/GONE are final (decision 7): a late heartbeat must not revive one. */
    if (w == NULL || hb == NULL || w->state == W_DEAD || w->state == W_GONE)
        return;

    w->cpu_load = hb->cpu_load > 100 ? 100 : hb->cpu_load;
    w->last_hb_ms = core_now();
    w->missed = 0;

    uint16_t n = hb->ntel;
    if (n > MAX_JOBS_PER_WORKER)
        n = MAX_JOBS_PER_WORKER;
    for (uint16_t i = 0; i < n; i++) {
        const m_tel_entry_t *e = &hb->tel[i];
        job_t *j = sched_job(e->job_id);
        /* Only trust telemetry for jobs this worker actually holds; a report
         * about a job that was rescued elsewhere is stale. */
        if (j == NULL || !core_worker_has_job(w, e->job_id))
            continue;
        uint64_t peak = j->tel.peak_rss_kb;
        if (e->t.peak_rss_kb > peak) peak = e->t.peak_rss_kb;
        if (e->t.rss_kb > peak)      peak = e->t.rss_kb;
        j->tel = e->t;
        j->tel.peak_rss_kb = peak;
    }

    fault_on_heartbeat(w);   /* SUSPECTED -> ALIVE (B4) */
    pass_request();          /* spec 4A: a heartbeat is a scheduling trigger */
}

/* Write a message into err (if given). */
static void set_err(char *err, size_t errlen, const char *msg)
{
    if (err != NULL && errlen > 0)
        strlcpy_osn(err, msg, errlen);
}

submit_status_t sched_submit(const job_spec_t *spec, const char *user,
                             uint32_t *job_id_out, char *err, size_t errlen)
{
    set_err(err, errlen, "");

    /* --- validate (Track A already checked syntax; this is the last guard) --- */
    if (spec == NULL || user == NULL || user[0] == '\0') {
        set_err(err, errlen, "[Client] Error: invalid submit request.\n");
        return SUBMIT_INVALID;
    }
    if (spec->path[0] == '\0') {
        set_err(err, errlen, "[Client] Error: missing program path.\n");
        return SUBMIT_INVALID;
    }
    if (spec->cores < 1 || spec->ram_mb < 1 || spec->time_s < 1) {
        set_err(err, errlen, "[Client] Error: -cores, -ram and -time must each be at least 1.\n");
        return SUBMIT_INVALID;
    }
    if (spec->prio < 1 || spec->prio > 3) {
        set_err(err, errlen, "[Client] Error: -prio must be 1, 2 or 3.\n");
        return SUBMIT_INVALID;
    }
    if (spec->ndeps < 0 || spec->ndeps > MAX_DEPS) {
        set_err(err, errlen, "[Client] Error: too many dependencies.\n");
        return SUBMIT_INVALID;
    }
    const char *slash = strrchr(spec->path, '/');
    if (slash != NULL && slash[1] == '\0') {
        set_err(err, errlen, "[Client] Error: program path names a directory.\n");
        return SUBMIT_INVALID;
    }

    /* --- the bounded queue (spec 4A): refuse at once, never block --- */
    if (g_admitted >= QUEUE_CAPACITY) {
        log_line("Job rejected: queue full (%d) for user %s", QUEUE_CAPACITY, user);
        set_err(err, errlen, "[Client] Queue is full (1024 jobs); job not submitted.\n");
        return SUBMIT_QUEUE_FULL;
    }
    if (g_max_job_id >= MAX_JOBS) {
        set_err(err, errlen, "[Client] Error: job table full.\n");
        return SUBMIT_INVALID;
    }

    /* --- create --- */
    uint32_t id = ++g_max_job_id;      /* FIRST_JOB_ID == 1, never reused */
    job_t *j = &g_jobs[id];
    memset(j, 0, sizeof *j);

    j->used = true;
    j->id = id;
    strlcpy_osn(j->user, user, sizeof j->user);
    j->spec = *spec;
    j->spec.path[OSN_PATH_MAX - 1] = '\0';         /* defensive termination */
    j->spec.hash[HASH_HEX_LEN] = '\0';

    j->submit_ms = core_now();
    j->eff_prio = spec->prio;
    j->attempt = 1;                    /* decision 5: 1-based */
    j->worker_id = -1;
    j->migrated_from = -1;
    j->pid = -1;

    /* Binary identity (Section 13). A bare command has no '/', e.g. "ls":
     * the worker finds it through PATH, nothing is transferred or hashed.
     * strrchr, not basename(): basename may modify its argument and behaves
     * differently on glibc and macOS. */
    j->is_bare = (slash == NULL);
    strlcpy_osn(j->name, slash ? slash + 1 : spec->path, sizeof j->name);
    strlcpy_osn(j->hash, j->spec.hash, sizeof j->hash);
    j->bin_size = spec->bin_size;
    j->cron_id = spec->cron_id;
    j->cron_run = spec->cron_run;

    /* Initial state. This is creation, not a transition, so we set it directly
     * and do NOT call out_job_state_changed. WAITING jobs are not in the queue
     * list (the pass never sees them) but they DO count against the cap. */
    if (spec->ndeps > 0) {
        j->state = JOB_WAITING;
    } else {
        j->state = JOB_QUEUED;
        j->queued_since_ms = j->submit_ms;
        queue_push(id);
    }
    g_admitted++;

    log_line("Job %u SUBMITTED by %s", id, user);
    if (job_id_out != NULL)
        *job_id_out = id;

    pass_request();                    /* spec 4A: a submit is a trigger */
    return SUBMIT_OK;
}

int sched_release_waiting(uint32_t job_id)
{
    job_t *j = sched_job(job_id);
    if (j == NULL || j->state != JOB_WAITING)
        return -1;
    /* No force flag needed: the job already counts against the cap. */
    if (core_job_set_state(j, JOB_QUEUED, 0, "dependencies satisfied") != 0)
        return -1;
    pass_request();
    return 0;
}

int sched_cancel_waiting(uint32_t job_id, const char *why)
{
    job_t *j = sched_job(job_id);
    if (j == NULL || j->state != JOB_WAITING)
        return -1;
    return core_job_set_state(j, JOB_CANCELLED, 0, why);
}

void sched_tick(int64_t now)
{
    /* Heartbeat timeouts first, so a worker that just died is not chosen. */
    fault_check(now);
    if (pass_due(now))
        pass_run(now);
}

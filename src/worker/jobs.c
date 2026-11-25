/* Job handling on the worker.
 *   C2: jobs_on_start (sandboxed launch of bare commands and cached binaries)
 *   C3: jobs_reap, finishing a job;  C4: jobs_on_kill, jobs_kill_all_silently */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cache.h"
#include "jobs.h"
#include "log.h"
#include "msg.h"
#include "sandbox.h"
#include "util.h"
#include "wconn.h"
#include "wjobs.h"
#include "worker.h"

/* Report a job that never got to run (W_JOB_DONE, FAILED / SETUP_FAILED). */
static void send_setup_failure(uint32_t job_id, const char *what, int err)
{
    m_job_done_t d;
    memset(&d, 0, sizeof d);
    d.job_id = job_id;
    d.result = RESULT_FAILED;
    d.end_reason = END_SETUP_FAILED;
    d.exit_code = -1;
    if (err != 0)
        snprintf(d.diagnosis, sizeof d.diagnosis, "Setup failed (%s): %s", what, strerror(err));
    else
        snprintf(d.diagnosis, sizeof d.diagnosis, "Setup failed (%s)", what);
    log_line("Job %u finished: %s", job_id, d.diagnosis);
    wconn_send(MSG_W_JOB_DONE, &d);
}

/* Fork the job. src_path = cached binary to copy in, or NULL for a bare command. */
static void launch(wjob_t *w, const char *src_path)
{
    log_line("Job %u ASSIGNED, forking...", w->job_id);

    spawn_req_t r;
    memset(&r, 0, sizeof r);
    r.job_id = w->job_id;
    r.cmd = w->req.cmd;
    r.src_path = src_path;
    r.ram_mb = w->req.ram_mb;
    r.time_s = w->req.time_s;
    r.as_root = g_cfg.as_root;
    r.nobody_uid = g_cfg.nobody_uid;
    r.nobody_gid = g_cfg.nobody_gid;
    r.ckpt = w->pending_ckpt;               /* NULL until C7 */
    r.ckpt_len = w->pending_ckpt_len;

    int errfd = -1;
    pid_t pid = sandbox_spawn(&r, &errfd);
    if (pid < 0) {
        /* fork() itself failed (e.g. EAGAIN: too many processes). Nothing runs,
         * so report it now instead of letting the scheduler wait forever. */
        send_setup_failure(w->job_id, "fork", errno);
        wjob_free(w);
        return;
    }

    w->pid = pid;
    w->err_pipe = errfd;      /* read by C3 once the child is reaped: EOF = exec worked */
    w->phase = WJ_RUNNING;
    w->start_ms = now_ms();
    w->deadline_ms = w->start_ms + (int64_t)w->req.time_s * 1000;   /* enforced in C3 */

    m_job_started_t st = { .job_id = w->job_id, .pid = (int32_t)pid };
    wconn_send(MSG_W_JOB_STARTED, &st);
    log_line("Job %u started (pid %d)", w->job_id, (int)pid);
}

/* Bare command => launch now. Hash => run from the cache, or ask for the binary. */
static void start_or_wait_for_binary(wjob_t *w)
{
    if (w->req.hash[0] == '\0') {
        w->cache_path[0] = '\0';
        launch(w, NULL);
        return;
    }
    char path[OSN_PATH_MAX];
    if (cache_lookup(w->req.hash, path, sizeof path) == 0) {
        strlcpy_osn(w->cache_path, path, sizeof w->cache_path);
        launch(w, w->cache_path);           /* C6 also marks it used (LRU) */
        return;
    }
    /* Not in the cache (never sent, evicted, or deleted by hand). The scheduler
     * answers W_CACHE_MISS with the binary, then S_START_JOB again (§7.6). */
    w->phase = WJ_PENDING_BIN;
    m_cache_miss_t miss;
    memset(&miss, 0, sizeof miss);
    miss.job_id = w->job_id;
    strlcpy_osn(miss.hash, w->req.hash, sizeof miss.hash);
    wconn_send(MSG_W_CACHE_MISS, &miss);
    log_line("Cache: missing %.8s..., asking scheduler", w->req.hash);
}

void jobs_on_start(const m_start_job_t *s)
{
    wjob_t *w = wjob_find(s->job_id);
    if (w != NULL) {
        if (w->phase == WJ_PENDING_BIN) {
            /* The repeat S_START_JOB after a cache miss (§7.6): the binary should
             * have arrived just before it. Try again with the new request. */
            w->req = *s;
            start_or_wait_for_binary(w);
            return;
        }
        /* Never run the same job twice on one worker. */
        log_line("Job %u is already running here; duplicate S_START_JOB ignored", s->job_id);
        return;
    }
    /* C5: if we are draining we still run it (never drop work silently). */

    w = wjob_alloc(s->job_id);
    if (w == NULL) {
        log_line("Job %u rejected: job table full (%d jobs)", s->job_id, MAX_JOBS_PER_WORKER);
        send_setup_failure(s->job_id, "worker job table full", 0);
        return;
    }
    w->req = *s;
    sandbox_job_dir(s->job_id, w->dir, sizeof w->dir);
    start_or_wait_for_binary(w);
}

void jobs_on_kill(const m_kill_job_t *k)
{
    /* STUB: C4 (kill handling) */
    log_line("received S_KILL_JOB for Job %u (handled in C4)", k->job_id);
}

void jobs_reap(void)
{
    /* STUB: C3 (wait4 loop with WNOHANG, then job_finish). Until then finished
     * jobs stay zombies and keep their slot; they are reaped by init when the
     * worker exits. */
}

void jobs_kill_all_silently(void)
{
    /* STUB: C4 (killpg SIGKILL each job, reap it, remove its dir, free the slot). */
}

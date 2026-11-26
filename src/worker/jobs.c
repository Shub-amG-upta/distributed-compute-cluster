/* Job handling on the worker.
 *   C2: jobs_on_start (sandboxed launch of bare commands and cached binaries)
 *   C3: jobs_reap + job_finish (reaping, diagnosis, final report, cleanup)
 *   C4: jobs_on_kill, jobs_kill_all_silently */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cache.h"
#include "ckpt.h"
#include "diag.h"
#include "jobs.h"
#include "log.h"
#include "monitor.h"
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

/* ru_maxrss is in KILOBYTES on Linux but in BYTES on macOS (see man getrusage on
 * each). Mixing them up reports a 20 MB job as 20 GB, or as 20 KB. */
static uint64_t maxrss_kb(const struct rusage *ru)
{
#ifdef __APPLE__
    return (uint64_t)ru->ru_maxrss / 1024;
#else
    return (uint64_t)ru->ru_maxrss;
#endif
}

static uint64_t tv_ms(struct timeval tv)
{
    return (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
}

/* The job's process has been reaped: report it and clean up.
 * Order matters (§7.6): remaining output -> final checkpoint -> W_JOB_DONE ->
 * delete the directory. All three messages travel on the same TCP connection,
 * so the scheduler (and a client following the logs) sees them in that order:
 * every line of output arrives before the job is declared finished. */
static void job_finish(wjob_t *w, int status, const struct rusage *ru)
{
    w->phase = WJ_FINISHING;

    /* Did the child report a setup failure? EOF means execvp succeeded: the
     * close-on-exec write end was closed by the exec itself. */
    if (w->err_pipe >= 0) {
        spawn_err_t e;
        if (sandbox_read_err(w->err_pipe, &e) == 1) {
            w->setup_stage = e.stage;
            w->setup_errno = e.err;
        }
    }

    /* a) the last output, b) the last checkpoint (C7), both BEFORE the report */
    monitor_send_output(w, true);
    ckpt_poll(w, true);

    /* c) why did it end? */
    m_job_done_t d;
    memset(&d, 0, sizeof d);
    d.job_id = w->job_id;
    job_result_t result;
    end_reason_t reason;
    int exit_code, term_signal;
    diag_describe(status, w->timed_out, w->mem_killed, w->kill_sent, w->kill_reason,
                  w->setup_stage, w->setup_errno, w->req.time_s, w->req.ram_mb,
                  &result, &reason, &exit_code, &term_signal, d.diagnosis, sizeof d.diagnosis);
    d.result = (uint8_t)result;
    d.end_reason = (uint8_t)reason;
    d.exit_code = exit_code;
    d.term_signal = term_signal;
    d.peak_rss_kb = maxrss_kb(ru);
    if (w->tel.peak_rss_kb > d.peak_rss_kb)
        d.peak_rss_kb = w->tel.peak_rss_kb;   /* C4's live samples may have seen more */
    d.cpu_ms = tv_ms(ru->ru_utime) + tv_ms(ru->ru_stime);

    /* d) the report. If the scheduler connection is down, wconn_send drops it:
     *    the scheduler will declare us dead and rescue the job anyway. */
    wconn_send(MSG_W_JOB_DONE, &d);
    log_line("Job %u finished: %s", w->job_id, d.diagnosis[0] ? d.diagnosis : "exit code 0");

    /* e) clean up (jobs_reap already killed any leftover processes of the group) */
    if (w->out_fd >= 0)
        close(w->out_fd);
    if (w->err_pipe >= 0)
        close(w->err_pipe);
    if (rm_rf(w->dir) < 0)
        log_line("Job %u: could not remove %s: %s", w->job_id, w->dir, strerror(errno));
    wjob_free(w);
}

/* Collect one exited child. First PEEK with waitid(WNOWAIT): the child stays a
 * zombie, so its pid (= its process-group id) cannot be reused yet. That makes
 * it safe to killpg() the group now, killing anything the job forked and left
 * running. Only then reap it with wait4(), which also returns its rusage.
 * (Doing killpg AFTER reaping could, in theory, hit an unrelated process that
 * got the recycled pid; as root that would be a real bug.)
 * Returns the pid reaped, 0 if no child has exited, -1 if there are no children. */
static pid_t reap_one(int *status, struct rusage *ru)
{
    siginfo_t si;
    memset(&si, 0, sizeof si);              /* si_pid stays 0 if nobody has exited */
    if (waitid(P_ALL, 0, &si, WEXITED | WNOHANG | WNOWAIT) < 0) {
        if (errno == EINTR)
            return 0;
        return -1;                          /* ECHILD: no children at all */
    }
    if (si.si_pid == 0)
        return 0;                           /* children exist, none has exited */
    pid_t pid = si.si_pid;
    if (wjob_find_pid(pid) != NULL)
        killpg(pid, SIGKILL);               /* stragglers only; the leader is already dead */
    pid_t r;
    while ((r = wait4(pid, status, 0, ru)) < 0 && errno == EINTR)
        ;                                   /* a zombie: wait4 returns at once */
    return r;
}

void jobs_reap(void)
{
    /* Signals don't queue: if three jobs die at once we may get ONE SIGCHLD (and
     * one self-pipe byte). So keep collecting until nobody else has exited.
     * WNOHANG = return instead of blocking while children are still alive.
     * Until a dead child is collected it stays a zombie: an entry in the kernel's
     * process table holding its exit status and resource usage. */
    for (;;) {
        int status = 0;
        struct rusage ru;
        memset(&ru, 0, sizeof ru);
        pid_t pid = reap_one(&status, &ru);
        if (pid <= 0)
            return;
        wjob_t *w = wjob_find_pid(pid);
        if (w == NULL)
            continue;                       /* not a job of ours any more (killed silently) */
        job_finish(w, status, &ru);
    }
}

void jobs_kill_all_silently(void)
{
    /* STUB: C4 (killpg SIGKILL each job, reap it, remove its dir, free the slot). */
}

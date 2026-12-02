/* 500 ms tick (spec §5A wall-clock + macOS memory, §5B output streaming,
 * §5D telemetry sampling, §14 migrate grace).
 *
 * Output tailing: the job writes into <dir>/output.log through its stdout/stderr.
 * The worker keeps its OWN read-only fd and an offset (out_off) and, every tick,
 * reads everything past that offset with pread(). A regular file never blocks:
 * read() returning 0 just means "nothing new yet", so this never stalls the loop.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#endif

#include "ckpt.h"
#include "log.h"
#include "monitor.h"
#include "msg.h"
#include "telemetry.h"
#include "wconn.h"
#include "wjobs.h"

#define OUT_CHUNK         65536               /* bytes per W_JOB_OUTPUT frame */
#define TICK_OUTPUT_MAX   (1024 * 1024)       /* per job per tick: a chatty job can't flood the tx buffer */
#define FINAL_OUTPUT_MAX  (4 * 1024 * 1024)   /* after the job ended; beyond this keep only the tail */

static void open_output(wjob_t *w)
{
    char path[128];
    snprintf(path, sizeof path, "%s/output.log", w->dir);
    /* O_CLOEXEC: this fd must not leak into jobs forked later. */
    w->out_fd = open(path, O_RDONLY | O_CLOEXEC);
    /* ENOENT is normal right after fork: the child hasn't created it yet. */
}

void monitor_send_output(wjob_t *w, bool final)
{
    if (w->out_fd < 0)
        open_output(w);
    if (w->out_fd < 0)
        return;

    struct stat st;
    if (fstat(w->out_fd, &st) == 0) {
        if (st.st_size < w->out_off)
            w->out_off = st.st_size;           /* the job truncated its own log: resync */
        if (final && st.st_size - w->out_off > FINAL_OUTPUT_MAX) {
            /* The job printed far more than anyone can use (the scheduler keeps
             * only the last LOGBUF_BYTES). Say so, and send just the tail. */
            char note[128];
            int len = snprintf(note, sizeof note, "\n[osn] %lld bytes of output skipped (too much output)\n",
                               (long long)(st.st_size - LOGBUF_BYTES - w->out_off));
            m_job_output_t m = { .job_id = w->job_id, .data = (const uint8_t *)note, .len = (uint32_t)len };
            wconn_send(MSG_W_JOB_OUTPUT, &m);
            w->out_off = st.st_size - LOGBUF_BYTES;
        }
    }

    uint8_t buf[OUT_CHUNK];
    size_t budget = final ? (size_t)FINAL_OUTPUT_MAX + LOGBUF_BYTES : TICK_OUTPUT_MAX;
    while (budget > 0) {
        size_t want = budget < sizeof buf ? budget : sizeof buf;
        /* pread: read at OUR offset, independent of the fd's file position. */
        ssize_t n = pread(w->out_fd, buf, want, w->out_off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;                             /* 0 = nothing new (yet) */
        m_job_output_t m = { .job_id = w->job_id, .data = buf, .len = (uint32_t)n };
        wconn_send(MSG_W_JOB_OUTPUT, &m);      /* copied into the tx buffer; no-op if disconnected */
        w->out_off += n;
        budget -= (size_t)n;
    }
}

int64_t monitor_next_deadline(void)
{
    int64_t best = INT64_MAX;
    int it = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL) {
        if (w->phase != WJ_RUNNING)
            continue;
        if (!w->timed_out && w->req.time_s > 0 && w->deadline_ms < best)
            best = w->deadline_ms;
        if (w->kill_deadline_ms > 0 && w->kill_deadline_ms < best)
            best = w->kill_deadline_ms;    /* end of a migrate grace period */
    }
    return best;
}

void monitor_enforce_deadlines(int64_t now)
{
    int it = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL) {
        if (w->phase != WJ_RUNNING)
            continue;
        /* Migrate grace over (spec §14): the job got SIGTERM 2 s ago and is
         * still alive (it ignored or is slow to handle SIGTERM). */
        if (w->kill_deadline_ms > 0 && now >= w->kill_deadline_ms) {
            w->kill_deadline_ms = 0;
            killpg(w->pid, SIGKILL);
            log_line("Job %u did not exit after SIGTERM; sent SIGKILL", w->job_id);
        }
        if (w->timed_out || w->req.time_s == 0 || now < w->deadline_ms)
            continue;
        /* RLIMIT_CPU only counts CPU time, so a job that sleeps or waits never
         * reaches it. The worker therefore enforces wall-clock time itself.
         * killpg = the whole process group: the job and anything it forked.
         * SIGKILL can't be caught or ignored. The report is written when the
         * job is reaped (jobs_reap -> job_finish), using timed_out. */
        w->timed_out = true;
        if (killpg(w->pid, SIGKILL) < 0 && errno != ESRCH)
            log_line("killpg(%d): %s", (int)w->pid, strerror(errno));
        log_line("Job %u killed (wall-clock timeout %us)", w->job_id, w->req.time_s);
    }
}

#ifdef __APPLE__
/* macOS does not enforce RLIMIT_AS, so poll the job's resident memory. */
static void check_rss(wjob_t *w)
{
    if (w->mem_killed || w->req.ram_mb == 0)
        return;
    struct proc_taskinfo ti;
    if (proc_pidinfo(w->pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) != (int)sizeof ti)
        return;                                /* gone, or not ours to inspect */
    uint64_t limit = (uint64_t)w->req.ram_mb * 1024 * 1024;
    if (ti.pti_resident_size > limit) {
        w->mem_killed = true;
        killpg(w->pid, SIGKILL);
        log_line("Job %u killed (memory %lluMB over the %uMB limit)", w->job_id,
                 (unsigned long long)(ti.pti_resident_size / (1024 * 1024)), w->req.ram_mb);
    }
}
#endif

void monitor_tick(int64_t now)
{
    monitor_enforce_deadlines(now);
    ckpt_expire(now);                          /* placed checkpoints whose START never came */
    int it = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL) {
        if (w->phase != WJ_RUNNING)
            continue;
        monitor_send_output(w, false);
#ifdef __APPLE__
        check_rss(w);
#endif
        telemetry_sample(w);                   /* C4 */
        ckpt_poll(w, false);                   /* C7 */
    }
}

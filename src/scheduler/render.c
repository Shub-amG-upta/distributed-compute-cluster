/*
 * render.c — `nodes` and `status` text (Track A, A3).
 *
 * Reads Track B's tables only through the read-only views in sched_api.h
 * (sched_worker_at, sched_job). Everything is built in an sb_t, which grows
 * with realloc, so a long table is never silently cut off.
 */
#include "render.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cron.h"
#include "deps.h"
#include "names.h"
#include "sched_api.h"
#include "util.h"

/* ------------------------------------------------------------ sb_t */

void sb_init(sb_t *sb)
{
    sb->cap = 256;
    sb->len = 0;
    sb->buf = xmalloc(sb->cap);
    sb->buf[0] = '\0';
}

void sb_printf(sb_t *sb, const char *fmt, ...)
{
    for (;;) {
        size_t room = sb->cap - sb->len;
        va_list ap;
        va_start(ap, fmt);
        /* vsnprintf returns the length it WOULD have written (excluding NUL).
         * If that does not fit in `room`, the output was truncated: grow and retry. */
        int n = vsnprintf(sb->buf + sb->len, room, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;                         /* encoding error: leave the buffer as it was */
        if ((size_t)n < room) {
            sb->len += (size_t)n;
            return;
        }
        size_t cap = sb->cap * 2;
        while (cap - sb->len <= (size_t)n)
            cap *= 2;
        sb->buf = xrealloc(sb->buf, cap);
        sb->cap = cap;
        sb->buf[sb->len] = '\0';            /* drop the truncated attempt */
    }
}

char *sb_take(sb_t *sb)
{
    char *s = sb->buf;
    sb->buf = NULL;
    sb->len = sb->cap = 0;
    return s;
}

/* ------------------------------------------------------------ nodes */

/*
 * --- Cluster Status ---
 * ID    Status      Cores (Free/Total)  RAM (Free/Total)  GPU (Free/Total)  Jobs  CPU
 * 1001  ALIVE       4 / 4               2048 / 2048       1 / 1             0     3%
 * ----------------------
 */
char *render_nodes(void)
{
    sb_t sb;
    sb_init(&sb);
    sb_printf(&sb, "--- Cluster Status ---\n");
    sb_printf(&sb, "%-6s%-12s%-20s%-18s%-18s%-6s%s\n",
              "ID", "Status", "Cores (Free/Total)", "RAM (Free/Total)", "GPU (Free/Total)", "Jobs", "CPU");
    int shown = 0;
    int n = sched_worker_count();
    for (int i = 0; i < n; i++) {
        const worker_t *w = sched_worker_at(i);
        if (!w || !w->used || w->state == W_GONE)
            continue;                       /* drained and gone for good */
        char cores[32], ram[32], gpu[32];
        snprintf(cores, sizeof cores, "%u / %u", w->free_cores, w->cores);
        snprintf(ram, sizeof ram, "%u / %u", w->free_ram_mb, w->ram_mb);
        snprintf(gpu, sizeof gpu, "%u / %u", w->free_gpus, w->gpus);
        sb_printf(&sb, "%-6d%-12s%-20s%-18s%-18s%-6u%u%%\n", (int)w->id,
                  worker_state_name(w->state), cores, ram, gpu, w->njobs, w->cpu_load);
        shown++;
    }
    if (shown == 0)
        sb_printf(&sb, "(no workers connected)\n");
    sb_printf(&sb, "----------------------\n");
    return sb_take(&sb);
}

/* ------------------------------------------------------------ status */

static unsigned long long kb_to_mb(uint64_t kb) { return (unsigned long long)(kb / 1024); }

static void line_checkpoint(sb_t *sb, const job_t *j)
{
    if (j->ckpt_seq == 0)
        return;
    long long ago = (long long)((now_ms() - j->ckpt_ms) / 1000);
    if (ago < 0)
        ago = 0;
    sb_printf(sb, "  - Checkpoint: #%u, %u bytes, %llds ago\n", j->ckpt_seq, j->ckpt_len, ago);
}

static void line_cron(sb_t *sb, const job_t *j)
{
    if (j->cron_id != 0)
        sb_printf(sb, "[Job %u] Spawned by: Cron %u (run #%u)\n", j->id, j->cron_id, j->cron_run);
}

static void render_waiting_on(sb_t *sb, const job_t *j)
{
    sb_printf(sb, "[Job %u] Waiting on: ", j->id);
    for (int i = 0; i < j->spec.ndeps; i++) {
        uint32_t d = j->spec.deps[i];
        const job_t *dj = sched_job(d);
        sb_printf(sb, "%sJob %u (%s)", i ? ", " : "", d, dj ? job_state_name(dj->state) : "unknown");
    }
    sb_printf(sb, "\n");
}

/* QUEUED, WAITING, LOST */
static void render_not_running(sb_t *sb, const job_t *j)
{
    sb_printf(sb, "[Job %u] Status: %s\n", j->id, job_state_name(j->state));
    sb_printf(sb, "[Job %u] User: %s\n", j->id, j->user);
    sb_printf(sb, "[Job %u] Command: %s (cores %u, ram %uMB, time %us, prio %u, gpu %u%s)\n",
              j->id, j->spec.path, j->spec.cores, j->spec.ram_mb, j->spec.time_s,
              j->spec.prio, j->spec.gpus, j->spec.preemptible ? ", preemptible" : "");
    if (j->spec.group)
        sb_printf(sb, "[Job %u] Group: %u\n", j->id, j->spec.group);
    sb_printf(sb, "[Job %u] Attempt: %u/%d\n", j->id, j->attempt, MAX_ATTEMPTS);
    sb_printf(sb, "[Job %u] Assigned to: None\n", j->id);
    if (sched_algo() == ALGO_PRIORITY && j->state != JOB_LOST)
        sb_printf(sb, "[Job %u] Effective priority: %u\n", j->id, j->eff_prio);
    if (j->state == JOB_WAITING && j->spec.ndeps > 0)
        render_waiting_on(sb, j);
    if (j->preempt_hold)
        sb_printf(sb, "[Job %u] Held until Job %u starts (preempted)\n", j->id, j->held_by_job);
    line_cron(sb, j);
}

/* RUNNING (spec §5D layout) */
static void render_running(sb_t *sb, const job_t *j)
{
    sb_printf(sb, "Job %u [RUNNING]\n", j->id);
    sb_printf(sb, "  - Current RAM: %lluMB / %uMB Limit\n", kb_to_mb(j->tel.rss_kb), j->spec.ram_mb);
    sb_printf(sb, "  - Page Faults: %llu\n", (unsigned long long)(j->tel.minflt + j->tel.majflt));
    sb_printf(sb, "  - CPU Time: %.1fs\n", (double)j->tel.cpu_ms / 1000.0);
    line_checkpoint(sb, j);
    sb_printf(sb, "[Job %u] User: %s\n", j->id, j->user);
    sb_printf(sb, "[Job %u] Assigned to: Worker %d\n", j->id, (int)j->worker_id);
    sb_printf(sb, "[Job %u] Attempt: %u/%d\n", j->id, j->attempt, MAX_ATTEMPTS);
    if (j->kill_pending)
        sb_printf(sb, "[Job %u] Stopping: %s requested by %s\n", j->id,
                  kill_reason_name(j->kill_reason), j->kill_by[0] ? j->kill_by : "scheduler");
    line_cron(sb, j);
}

/* COMPLETED, FAILED, CANCELLED, FAILED_PERMANENT */
static void render_terminal(sb_t *sb, const job_t *j)
{
    sb_printf(sb, "Job %u [%s]\n", j->id, job_state_name(j->state));
    const char *dep_reason = deps_cancel_reason(j->id);
    if (j->diagnosis[0])
        sb_printf(sb, "  - Diagnosis: %s\n", j->diagnosis);
    else if (dep_reason)
        sb_printf(sb, "  - Diagnosis: %s\n", dep_reason);
    sb_printf(sb, "  - Peak RAM: %lluMB / %uMB Limit\n", kb_to_mb(j->tel.peak_rss_kb), j->spec.ram_mb);
    sb_printf(sb, "  - CPU Time: %.1fs\n", (double)j->tel.cpu_ms / 1000.0);
    line_checkpoint(sb, j);
    sb_printf(sb, "[Job %u] User: %s\n", j->id, j->user);
    if (j->worker_id >= 0)
        sb_printf(sb, "[Job %u] Ran on: Worker %d\n", j->id, (int)j->worker_id);
    else
        sb_printf(sb, "[Job %u] Ran on: None\n", j->id);
    line_cron(sb, j);
}

char *render_status(const job_t *j)
{
    sb_t sb;
    sb_init(&sb);
    if (j->state == JOB_RUNNING)
        render_running(&sb, j);
    else if (job_state_is_terminal(j->state))
        render_terminal(&sb, j);
    else
        render_not_running(&sb, j);
    return sb_take(&sb);
}

/* ------------------------------------------------------------ crons */

/*
 * ID  Every  Runs  User        State      Command
 * 1   30s    4     lordz       ACTIVE     hello (cores 1, ram 64MB, time 5s, prio 2)
 */
char *render_crons(void)
{
    sb_t sb;
    sb_init(&sb);
    sb_printf(&sb, "%-4s%-7s%-6s%-12s%-11s%s\n", "ID", "Every", "Runs", "User", "State", "Command");
    int n = cron_count();
    for (int i = 0; i < n; i++) {
        const cron_t *c = cron_at(i);
        char every[16];
        snprintf(every, sizeof every, "%us", c->every_s);
        sb_printf(&sb, "%-4u%-7s%-6u%-12s%-11s%s (cores %u, ram %uMB, time %us, prio %u)\n",
                  c->id, every, c->runs, c->user, c->cancelled ? "CANCELLED" : "ACTIVE",
                  c->spec.path, c->spec.cores, c->spec.ram_mb, c->spec.time_s, c->spec.prio);
    }
    if (n == 0)
        sb_printf(&sb, "(no cron templates)\n");
    return sb_take(&sb);
}

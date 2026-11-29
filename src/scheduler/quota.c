/* quota.c — fair-share user quotas (spec 11).
 *
 * Rule: a user holding MORE THAN 50% of the cluster's cores is skipped while
 * a different user, who is not over quota, has a QUEUED job — even if the
 * skipped job has higher priority, and under FIFO too. Exactly 50% is not over.
 *
 * Integer test, no floating point:   over  <=>  2 * held > total
 *   held  = cores of the user's jobs that currently book resources on a worker
 *   total = cores of every worker that is not DEAD or GONE (decision 14:
 *           SUSPECTED and DRAINING still count; they are still in the cluster)
 *
 * This check is Order step 2, BEFORE matching: it decides whose turn it is,
 * independent of where things fit. A quota skip is a "skip", not a "no match",
 * so it never stops a FIFO pass.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quota.h"
#include "core.h"
#include "names.h"
#include "log.h"
#include "util.h"

/* ---------- per-pass snapshot ---------- */
#define QUOTA_MAX_USERS 512   /* distinct usernames seen in one pass */

typedef struct {
    char     name[USERNAME_MAX];
    uint64_t held;            /* cores booked by this user's jobs */
} quota_user_t;

static quota_user_t g_users[QUOTA_MAX_USERS];
static int          g_nusers;
static uint64_t     g_total;          /* cluster cores (not DEAD / GONE) */
static job_t      **g_order;          /* this pass's sorted jobs (owned by pass.c) */
static int          g_norder;

/* ---------- skip pairs already logged (decision 13) ---------- */
typedef struct { uint32_t skipped, favoured; } quota_pair_t;
static quota_pair_t *g_pairs;
static int           g_npairs, g_pairs_cap;

void quota_reset(void)
{
    g_nusers = 0;
    g_total = 0;
    g_order = NULL;
    g_norder = 0;
    free(g_pairs);
    g_pairs = NULL;
    g_npairs = g_pairs_cap = 0;
}

/* Find (or create) a user's entry. NULL only if the table is full. */
static quota_user_t *user_entry(const char *name, bool create)
{
    for (int i = 0; i < g_nusers; i++)
        if (strcmp(g_users[i].name, name) == 0)
            return &g_users[i];
    if (!create || g_nusers >= QUOTA_MAX_USERS)
        return NULL;
    quota_user_t *u = &g_users[g_nusers++];
    strlcpy_osn(u->name, name, sizeof u->name);
    u->held = 0;
    return u;
}

static uint64_t held_by(const char *name)
{
    quota_user_t *u = user_entry(name, false);
    return u ? u->held : 0;
}

static bool over_quota(const char *name)
{
    if (g_total == 0)
        return false;                       /* no cluster, nobody is over */
    return 2 * held_by(name) > g_total;     /* exactly 50% is NOT over */
}

void quota_pass_begin(int64_t now)
{
    g_nusers = 0;
    g_total = 0;

    int nw = sched_worker_count();
    for (int i = 0; i < nw; i++) {
        worker_t *w = sched_worker_at(i);
        if (w == NULL)
            continue;
        if (w->state != W_DEAD && w->state != W_GONE)
            g_total += w->cores;

        /* Every job in a worker's list books cores there: RUNNING jobs, and
         * jobs being killed (their cores are still held until W_JOB_DONE). */
        for (uint32_t k = 0; k < w->njobs; k++) {
            job_t *j = sched_job(w->jobs[k]);
            if (j == NULL)
                continue;
            quota_user_t *u = user_entry(j->user, true);
            if (u != NULL)
                u->held += j->spec.cores;
        }
    }
}

void quota_set_order(job_t **order, int n)
{
    /* Valid only during this pass: pass.c frees the array afterwards. */
    g_order = order;
    g_norder = n;
}

/* Remember that (skipped, favoured) was logged. Returns true if it is new. */
static bool remember_pair(uint32_t skipped, uint32_t favoured)
{
    for (int i = 0; i < g_npairs; i++)
        if (g_pairs[i].skipped == skipped && g_pairs[i].favoured == favoured)
            return false;
    if (g_npairs == g_pairs_cap) {
        g_pairs_cap = g_pairs_cap ? g_pairs_cap * 2 : 16;
        g_pairs = xrealloc(g_pairs, (size_t)g_pairs_cap * sizeof *g_pairs);
    }
    g_pairs[g_npairs].skipped = skipped;
    g_pairs[g_npairs].favoured = favoured;
    g_npairs++;
    return true;
}

bool quota_should_skip(job_t *j)
{
    if (j == NULL || !over_quota(j->user))
        return false;

    /* Is someone else, not over quota themselves, waiting? The favoured job
     * is the FIRST such job in this pass's order, i.e. the one that gets the
     * turn. Held (preempted) jobs can't run yet, so they don't count. */
    for (int i = 0; i < g_norder; i++) {
        job_t *o = g_order[i];
        if (o == j || o->state != JOB_QUEUED || o->preempt_hold)
            continue;
        if (strcmp(o->user, j->user) == 0 || over_quota(o->user))
            continue;

        /* Passes run up to every 100 ms: log each pair once (decision 13). */
        if (remember_pair(j->id, o->id))
            log_line("Skipping Job %u (user %s, quota exceeded) in favor of Job %u (user %s)",
                     j->id, j->user, o->id, o->user);
        return true;
    }
    return false;   /* nobody else is waiting: nothing changes (spec 11) */
}

void quota_on_job_started(job_t *j)
{
    /* Mid-pass update: if this start pushes the user over 50%, the user's
     * next job in this same pass is already treated as over quota. */
    quota_user_t *u = user_entry(j->user, true);
    if (u != NULL)
        u->held += j->spec.cores;
}

void quota_on_job_state(job_t *j, job_state_t from, job_state_t to)
{
    /* A job that leaves QUEUED can no longer be skipped or favoured: forget
     * its pairs, so a NEW skip involving it later would be logged again. */
    if (from != JOB_QUEUED)
        return;
    int k = 0;
    for (int i = 0; i < g_npairs; i++)
        if (g_pairs[i].skipped != j->id && g_pairs[i].favoured != j->id)
            g_pairs[k++] = g_pairs[i];
    g_npairs = k;
}

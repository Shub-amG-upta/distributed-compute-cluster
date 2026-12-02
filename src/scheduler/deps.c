/*
 * deps.c — job dependencies and groups (Track A, A7; spec §8).
 *
 * THE GRAPH IS A DAG. A job can only depend on jobs that already exist when it
 * is submitted (its own id does not exist yet), so every edge points from a
 * newer job to an older one and a cycle is impossible.
 *
 * REVERSE INDEX. dependents[X] lists the jobs waiting on X. When X finishes we
 * look only at those jobs, never at every WAITING job.
 *
 * GROUPS are resolved at submit time: "-depends-on g3" means "the jobs in
 * group 3 right now". A job that joins group 3 later is not waited for.
 *
 * CASCADE WITH A WORKLIST. When X fails, its dependents are cancelled, whose
 * cancellation cancels THEIR dependents, and so on. Doing that recursively
 * would re-enter Track B's state machine from inside its own callback
 * (sched_cancel_waiting -> out_job_state_changed -> here -> sched_cancel_waiting
 * ...), with unbounded stack depth on a long chain. Instead each state change
 * is only pushed onto a queue (deps_on_job_state), and deps_drain() handles the
 * changes one at a time from the event loop, after Track B has returned. That
 * also keeps events in a natural order: "Job 1 COMPLETED" (sent by B after the
 * state change) arrives before "Job 2 moved from WAITING to QUEUED".
 */
#include "deps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "names.h"
#include "sched_api.h"
#include "util.h"

/* ------------------------------------------------------- id lists */

typedef struct {
    uint32_t *ids;
    int       n, cap;
} idlist_t;

static void idlist_add(idlist_t *l, uint32_t id)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? 2 * l->cap : 4;
        l->ids = xrealloc(l->ids, (size_t)l->cap * sizeof *l->ids);
    }
    l->ids[l->n++] = id;
}

static idlist_t g_dependents[MAX_JOBS + 1];   /* dependents[X] = jobs that list X as a dep */
static char    *g_reason[MAX_JOBS + 1];       /* why a job was cancelled by a dependency */

const char *deps_cancel_reason(uint32_t job_id)
{
    return (job_id >= 1 && job_id <= MAX_JOBS) ? g_reason[job_id] : NULL;
}

typedef struct {
    uint32_t group;
    idlist_t members;
} group_t;

static group_t *g_groups;
static int      g_ngroups, g_groups_cap;

static group_t *group_find(uint32_t g, bool create)
{
    for (int i = 0; i < g_ngroups; i++)
        if (g_groups[i].group == g)
            return &g_groups[i];
    if (!create)
        return NULL;
    if (g_ngroups == g_groups_cap) {
        g_groups_cap = g_groups_cap ? 2 * g_groups_cap : 8;
        g_groups = xrealloc(g_groups, (size_t)g_groups_cap * sizeof *g_groups);
    }
    group_t *gr = &g_groups[g_ngroups++];
    memset(gr, 0, sizeof *gr);
    gr->group = g;
    return gr;
}

/* --------------------------------------------------------- resolve */

static bool add_dep(job_spec_t *spec, uint32_t id, char *err, size_t errlen)
{
    for (int i = 0; i < spec->ndeps; i++)
        if (spec->deps[i] == id)
            return true;                  /* duplicate: keep one */
    if (spec->ndeps == MAX_DEPS) {
        snprintf(err, errlen, "too many dependencies (at most %d).", MAX_DEPS);
        return false;
    }
    spec->deps[spec->ndeps++] = id;
    return true;
}

int deps_resolve(const char *text, job_spec_t *spec, char *err, size_t errlen)
{
    spec->ndeps = 0;
    const char *p = text;
    if (*p == '\0')
        goto bad;
    for (;;) {
        /* one token: "<digits>" or "g<digits>", up to ',' or the end */
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char tok[32];
        if (len == 0 || len >= sizeof tok)
            goto bad;
        memcpy(tok, p, len);
        tok[len] = '\0';

        bool is_group = tok[0] == 'g';
        uint32_t n;
        if (parse_u32(is_group ? tok + 1 : tok, &n) != 0)
            goto bad;

        if (is_group) {
            group_t *gr = n ? group_find(n, false) : NULL;
            if (!gr || gr->members.n == 0) {
                snprintf(err, errlen, "unknown group g%u.", n);
                return -1;
            }
            /* expand to the CURRENT members: later members are not included */
            for (int i = 0; i < gr->members.n; i++)
                if (!add_dep(spec, gr->members.ids[i], err, errlen))
                    return -1;
        } else {
            if (sched_job(n) == NULL) {
                snprintf(err, errlen, "unknown job %u.", n);
                return -1;
            }
            if (!add_dep(spec, n, err, errlen))
                return -1;
        }
        if (!end)
            break;
        p = end + 1;
    }
    return 0;

bad:
    snprintf(err, errlen, "bad -depends-on list '%s' (use job ids and g<group>, e.g. 1,2,g3).", text);
    return -1;
}

void deps_note_job(const job_t *job)
{
    if (!job || job->id == 0 || job->id > MAX_JOBS)
        return;
    if (job->spec.group > 0)
        idlist_add(&group_find(job->spec.group, true)->members, job->id);
    for (int i = 0; i < job->spec.ndeps; i++) {
        uint32_t d = job->spec.deps[i];
        if (d >= 1 && d <= MAX_JOBS)
            idlist_add(&g_dependents[d], job->id);
    }
}

/* ------------------------------------------------- release / cancel */

static bool is_failure(job_state_t s)
{
    return s == JOB_FAILED || s == JOB_FAILED_PERMANENT || s == JOB_CANCELLED;
}

static bool all_deps_completed(const job_t *w)
{
    for (int i = 0; i < w->spec.ndeps; i++) {
        const job_t *d = sched_job(w->spec.deps[i]);
        if (!d || d->state != JOB_COMPLETED)
            return false;
    }
    return true;
}

static void release(const job_t *w)
{
    uint32_t id = w->id;
    char user[USERNAME_MAX];
    strlcpy_osn(user, w->user, sizeof user);
    if (sched_release_waiting(id) == 0)
        out_event(user, "Job %u moved from WAITING to QUEUED (dependency satisfied).", id);
}

static void cancel_for(const job_t *w, uint32_t dep_id, job_state_t dep_state)
{
    uint32_t id = w->id;
    char user[USERNAME_MAX], why[96];
    strlcpy_osn(user, w->user, sizeof user);
    snprintf(why, sizeof why, "dependency Job %u %s", dep_id, job_state_name(dep_state));
    /* B moves it WAITING -> CANCELLED and calls out_job_state_changed, which
     * puts this job on the worklist: that is how the cascade continues. */
    if (sched_cancel_waiting(id, why) == 0) {
        if (id <= MAX_JOBS && !g_reason[id]) {
            g_reason[id] = xmalloc(strlen(why) + 1);       /* shown by `status` */
            strcpy(g_reason[id], why);
        }
        out_event(user, "Job %u CANCELLED (dependency Job %u %s).", id, dep_id,
                  job_state_name(dep_state));
    }
}

void deps_after_submit(uint32_t job_id)
{
    const job_t *w = sched_job(job_id);
    if (!w || w->state != JOB_WAITING)
        return;
    for (int i = 0; i < w->spec.ndeps; i++) {
        const job_t *d = sched_job(w->spec.deps[i]);
        if (d && is_failure(d->state)) {
            cancel_for(w, d->id, d->state);
            return;
        }
    }
    if (all_deps_completed(w))
        release(w);
}

/* ----------------------------------------------------------- worklist */

typedef struct { uint32_t job_id; job_state_t to; } change_t;

static change_t *g_work;
static int       g_work_head, g_work_len, g_work_cap;

static void work_push(uint32_t job_id, job_state_t to)
{
    if (g_work_head + g_work_len == g_work_cap) {
        if (g_work_head > 0) {            /* reuse the consumed space at the front */
            memmove(g_work, g_work + g_work_head, (size_t)g_work_len * sizeof *g_work);
            g_work_head = 0;
        } else {
            g_work_cap = g_work_cap ? 2 * g_work_cap : 64;
            g_work = xrealloc(g_work, (size_t)g_work_cap * sizeof *g_work);
        }
    }
    g_work[g_work_head + g_work_len++] = (change_t){ job_id, to };
}

/* One finished dependency X: look at the jobs waiting on it. */
static void process(uint32_t x, job_state_t to)
{
    if (x == 0 || x > MAX_JOBS)
        return;
    idlist_t *l = &g_dependents[x];
    for (int i = 0; i < l->n; i++) {
        const job_t *w = sched_job(l->ids[i]);
        if (!w || w->state != JOB_WAITING)
            continue;
        if (to == JOB_COMPLETED) {
            if (all_deps_completed(w))     /* a diamond waits for every branch */
                release(w);
        } else {
            cancel_for(w, x, to);
        }
    }
}

void deps_on_job_state(const job_t *job, job_state_t from, job_state_t to)
{
    (void)from;
    if (to == JOB_COMPLETED || is_failure(to))   /* only these settle a dependency */
        work_push(job->id, to);
}

void deps_drain(void)
{
    static bool draining;
    if (draining)
        return;                           /* never nested; the loop below finishes the job */
    draining = true;
    while (g_work_len > 0) {
        change_t c = g_work[g_work_head++];
        g_work_len--;
        process(c.job_id, c.to);          /* may push more changes: handled in this loop */
    }
    g_work_head = 0;
    draining = false;
}

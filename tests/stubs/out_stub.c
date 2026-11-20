/* out_stub.c — see out_stub.h. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "out_stub.h"
#include "util.h"

out_stub_start_t  out_stub_starts[OUT_STUB_MAX];
int               out_stub_nstarts;
out_stub_kill_t   out_stub_kills[OUT_STUB_MAX];
int               out_stub_nkills;
int32_t           out_stub_disconnects[OUT_STUB_MAX];
int               out_stub_ndisconnects;
out_stub_event_t  out_stub_events[OUT_STUB_MAX_EVENTS];
int               out_stub_nevents;
out_stub_change_t out_stub_changes[OUT_STUB_MAX];
int               out_stub_nchanges;

void out_stub_reset(void)
{
    out_stub_nstarts = out_stub_nkills = out_stub_ndisconnects = 0;
    out_stub_nevents = out_stub_nchanges = 0;
}

void out_start_job(int32_t wid, const job_t *job, bool worker_has_binary)
{
    if (out_stub_nstarts < OUT_STUB_MAX) {
        out_stub_start_t *s = &out_stub_starts[out_stub_nstarts];
        s->wid = wid;
        s->job_id = job->id;
        s->has_binary = worker_has_binary;
        s->ckpt_len = job->ckpt_len;
        s->attempt = job->attempt;
    }
    out_stub_nstarts++;
}

void out_kill_job(int32_t wid, uint32_t job_id, kill_reason_t why)
{
    if (out_stub_nkills < OUT_STUB_MAX) {
        out_stub_kills[out_stub_nkills].wid = wid;
        out_stub_kills[out_stub_nkills].job_id = job_id;
        out_stub_kills[out_stub_nkills].why = why;
    }
    out_stub_nkills++;
}

void out_disconnect_worker(int32_t wid)
{
    if (out_stub_ndisconnects < OUT_STUB_MAX)
        out_stub_disconnects[out_stub_ndisconnects] = wid;
    out_stub_ndisconnects++;
}

void out_event(const char *user, const char *fmt, ...)
{
    if (out_stub_nevents < OUT_STUB_MAX_EVENTS) {
        out_stub_event_t *e = &out_stub_events[out_stub_nevents];
        strlcpy_osn(e->user, user ? user : "", sizeof e->user);
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e->text, sizeof e->text, fmt, ap);
        va_end(ap);
        printf("[stub event -> %s] %s\n", e->user, e->text);
    }
    out_stub_nevents++;
}

void out_job_state_changed(const job_t *job, job_state_t from, job_state_t to)
{
    if (out_stub_nchanges < OUT_STUB_MAX) {
        out_stub_changes[out_stub_nchanges].job_id = job->id;
        out_stub_changes[out_stub_nchanges].from = from;
        out_stub_changes[out_stub_nchanges].to = to;
    }
    out_stub_nchanges++;
}

int out_stub_find_event(const char *substr)
{
    int n = out_stub_nevents < OUT_STUB_MAX_EVENTS ? out_stub_nevents : OUT_STUB_MAX_EVENTS;
    for (int i = 0; i < n; i++)
        if (strstr(out_stub_events[i].text, substr) != NULL)
            return i;
    return -1;
}

int out_stub_count_events(const char *substr)
{
    int n = out_stub_nevents < OUT_STUB_MAX_EVENTS ? out_stub_nevents : OUT_STUB_MAX_EVENTS;
    int c = 0;
    for (int i = 0; i < n; i++)
        if (strstr(out_stub_events[i].text, substr) != NULL)
            c++;
    return c;
}

int out_stub_find_change(uint32_t job_id, job_state_t from, job_state_t to)
{
    int n = out_stub_nchanges < OUT_STUB_MAX ? out_stub_nchanges : OUT_STUB_MAX;
    for (int i = 0; i < n; i++)
        if (out_stub_changes[i].job_id == job_id &&
            out_stub_changes[i].from == from && out_stub_changes[i].to == to)
            return i;
    return -1;
}

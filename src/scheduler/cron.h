/* -every cron templates (spec §12). Track A, A7. */
#ifndef OSN_CRON_H
#define OSN_CRON_H
#include <stddef.h>
#include <stdint.h>
#include "types.h"

typedef struct {
    bool       used;
    uint32_t   id;              /* FIRST_CRON_ID, ...: own numbering, not job ids */
    char       user[USERNAME_MAX];
    job_spec_t spec;            /* copied into every injected job (every_s cleared) */
    uint32_t   every_s;
    int64_t    next_due_ms;     /* monotonic clock */
    uint32_t   due;             /* run numbers handed out so far (injected + skipped) */
    uint32_t   runs;            /* copies actually injected */
    bool       cancelled;
} cron_t;

/* Store a template (it does not inject yet: call cron_inject_now after replying). */
int  cron_register(const job_spec_t *spec, const char *user, uint32_t *id_out, char *err, size_t errlen);

/* Inject the next run of a template right now (the first run happens at registration). */
void cron_inject_now(uint32_t id);

/* Called every TICK_MS: injects every template whose time has come. */
void cron_tick(int64_t now);

/* 0 = cancelled; -1 = refused. msg receives the complete reply line(s). */
int  cron_cancel(uint32_t id, char *msg, size_t msglen);

/* read-only views for rendering */
int           cron_count(void);
const cron_t *cron_at(int idx);

/* at most this many overdue runs are injected in one tick, then the schedule resyncs */
#define CRON_MAX_CATCHUP 3

#endif /* OSN_CRON_H */

/* The worker's job table: one wjob_t per job this worker is currently handling.
 *
 * The record is defined now for the WHOLE lifecycle (C1..C7) so later days only
 * fill in fields instead of changing the layout. Field comments say which day
 * starts using each field. */
#ifndef OSN_WJOBS_H
#define OSN_WJOBS_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "protocol.h"

typedef enum {
    WJ_FREE = 0,       /* slot unused */
    WJ_PENDING_BIN,    /* C2/C6: waiting for the binary to arrive (cache miss) */
    WJ_RUNNING,        /* C2: forked, process alive (or not yet reaped) */
    WJ_FINISHING       /* C3: reaped, sending the final output/checkpoint/done */
} wjob_phase_t;

typedef struct {
    bool          used;
    uint32_t      job_id;
    wjob_phase_t  phase;
    m_start_job_t req;                 /* copy of S_START_JOB */
    pid_t         pid;                 /* also the process-group id (setpgid in child); -1 if none */
    int64_t       start_ms, deadline_ms; /* wall-clock limit (C3) */
    char          dir[64];             /* "/tmp/osn_job_<id>" */
    int           out_fd;              /* C3: read fd tailing output.log, -1 if not open */
    off_t         out_off;             /* C3: how far output.log has been sent */
    int           err_pipe;            /* C2: CLOEXEC setup-error pipe read end, -1 if none */
    int           setup_stage, setup_errno; /* C2/C3: child setup failure, stage -1 = none */
    bool          kill_sent;           /* C4 */
    kill_reason_t kill_reason;         /* C4 */
    int64_t       kill_deadline_ms;    /* C4: migrate grace (SIGTERM -> SIGKILL) */
    bool          timed_out, mem_killed; /* C3 */
    telemetry_t   tel;                 /* C4: latest sample, peak_rss_kb is a running max */
    uint8_t      *pending_ckpt;        /* C7: copy of S_CKPT_PUT data (malloc), or NULL */
    uint32_t      pending_ckpt_len;
    bool          ck_have;             /* C7: last checkpoint tuple seen */
    uint64_t      ck_ino, ck_size;
    int64_t       ck_mtime_ns;
    bool          ck_too_big;          /* C7: "too large" already logged for this version */
    char          cache_path[OSN_PATH_MAX]; /* C6: cached binary used by this job ("" if bare) */
    bool          started_on_arrival;  /* C6: started by S_BIN_END after a cache miss; the
                                          scheduler's repeat S_START_JOB is then expected */
} wjob_t;

/* Take a free slot for job_id. Returns NULL if the table is full or job_id is
 * already in the table (the caller logs why). The slot starts with pid = -1,
 * out_fd = -1, err_pipe = -1, setup_stage = -1 and phase WJ_FREE. */
wjob_t *wjob_alloc(uint32_t job_id);

wjob_t *wjob_find(uint32_t job_id);   /* NULL if not in the table */
wjob_t *wjob_find_pid(pid_t pid);     /* NULL if no job has that pid */

/* Release a slot: frees pending_ckpt and clears the record. Does NOT close fds
 * or kill processes; the caller (jobs.c) does that first. */
void    wjob_free(wjob_t *w);

int     wjob_count_active(void);      /* number of used slots */

/* Iteration over used slots:
 *     int it = 0; wjob_t *w;
 *     while ((w = wjob_next(&it)) != NULL) { ... }
 * It is safe to wjob_free(w) inside the loop. */
wjob_t *wjob_next(int *it);

#endif

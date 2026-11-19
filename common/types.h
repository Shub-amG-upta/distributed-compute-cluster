#ifndef OSN_TYPES_H
#define OSN_TYPES_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* ---------- limits & tunables (spec values are marked) ---------- */
#define QUEUE_CAPACITY          1024    /* spec 4A: QUEUED+WAITING jobs accepted from clients */
#define MAX_JOBS                8192    /* job table size, including finished jobs */
#define MAX_WORKERS             128     /* worker table size, including DEAD/GONE */
#define MAX_JOBS_PER_WORKER     64
#define MAX_DEPS                64
#define MAX_CRONS               256
#define MAX_ATTEMPTS            3       /* spec 4C: retry limit, 3 attempts total */
#define HEARTBEAT_MS            2000    /* spec 4C */
#define HB_GRACE_MS             500     /* jitter allowance before counting a miss */
#define MISSED_TO_SUSPECT       1       /* spec 4C */
#define MISSED_TO_DEAD          3       /* spec 4C */
#define AGING_STEP_MS           10000   /* spec 4B */
#define PASS_MAX_INTERVAL_MS    1000    /* spec 4A: pass at least once per second */
#define TICK_MS                 100     /* scheduler loop tick */
#define WORKER_TICK_MS          500     /* spec 5B/14: output + checkpoint polling */
#define MIGRATE_GRACE_MS        2000    /* spec 14: SIGTERM then SIGKILL 2 s later */
#define LOGBUF_BYTES            65536   /* spec 6: keep last 64 KB per job */
#define CKPT_MAX_BYTES          65536
#define BIN_CHUNK_BYTES         65536
#define MAX_FRAME_BYTES         (4u * 1024u * 1024u)
#define USERNAME_MAX            32      /* 31 chars + NUL (spec 3) */
#define HASH_HEX_LEN            64      /* SHA-256 as lowercase hex */
#define OSN_PATH_MAX            1024
#define DEFAULT_DISCOVERY_PORT  9999
#define DISCOVERY_TIMEOUT_MS    2000    /* spec 2C: wait up to 2 s per attempt */
#define DISCOVERY_ATTEMPTS      3       /* spec 2C */
#define DEFAULT_CACHE_MB        512     /* spec 13 */
#define NPROC_LIMIT             64      /* spec 5A step 5 */
#define FIRST_WORKER_ID         1001
#define FIRST_JOB_ID            1
#define FIRST_CRON_ID           1

/* ---------- states ---------- */
typedef enum {
    JOB_WAITING = 0, JOB_QUEUED, JOB_RUNNING, JOB_COMPLETED, JOB_FAILED,
    JOB_CANCELLED, JOB_LOST, JOB_FAILED_PERMANENT
} job_state_t;

typedef enum {
    W_ALIVE = 0, W_SUSPECTED, W_DEAD, W_DRAINING,
    W_GONE          /* drained and disconnected cleanly; never comes back */
} worker_state_t;

typedef enum { ALGO_FIFO = 0, ALGO_PRIORITY } sched_algo_t;

/* Why a run ended (worker -> scheduler in W_JOB_DONE). */
typedef enum {
    END_NONE = 0,
    END_EXITED,        /* exited by itself (code in exit_code) */
    END_SIGNALED,      /* killed by a signal the worker did not send */
    END_TIMEOUT,       /* worker's wall-clock deadline, or SIGXCPU */
    END_MEMORY,        /* macOS RSS limit kill */
    END_CANCELLED,     /* S_KILL_JOB reason KILL_CANCEL */
    END_PREEMPTED,     /* S_KILL_JOB reason KILL_PREEMPT */
    END_MIGRATED,      /* S_KILL_JOB reason KILL_MIGRATE */
    END_EXEC_FAILED,   /* execvp failed -> exit code 127 */
    END_SETUP_FAILED   /* chdir/chown/setuid/setrlimit/... failed before exec */
} end_reason_t;

typedef enum { RESULT_COMPLETED = 1, RESULT_FAILED = 2, RESULT_KILLED = 3 } job_result_t;
typedef enum { KILL_CANCEL = 1, KILL_PREEMPT = 2, KILL_MIGRATE = 3 } kill_reason_t;

/* ---------- what a client asked for ---------- */
typedef struct {
    char     path[OSN_PATH_MAX];  /* absolute path to a file, or bare command name (no '/') */
    uint32_t cores, ram_mb, time_s, prio, gpus;
    bool     preemptible;
    uint32_t group;               /* 0 = no group */
    uint32_t every_s;             /* 0 = normal job; >0 only on cron templates */
    int      ndeps;
    uint32_t deps[MAX_DEPS];      /* resolved job ids (g<id> already expanded by Track A) */
    /* filled by Track A before sched_submit(); Track B copies them into job_t */
    char     hash[HASH_HEX_LEN + 1];  /* SHA-256 of the file; "" for bare commands (A6) */
    uint64_t bin_size;                /* file size in bytes; 0 for bare commands (A6) */
    uint32_t cron_id, cron_run;       /* set on copies spawned by a cron template (A7), else 0 */
} job_spec_t;

typedef struct {
    uint64_t rss_kb, peak_rss_kb, minflt, majflt, cpu_ms;
} telemetry_t;

/* ---------- scheduler's job record (owned by Track B's core.c) ----------
 * Track A only READS job_t (via sched_job). Everything A needs to set goes in
 * job_spec_t before sched_submit(). B derives: is_bare = (no '/' in path),
 * name = basename(path), hash/bin_size/cron_id/cron_run copied from spec. */
typedef struct {
    bool         used;
    uint32_t     id;
    char         user[USERNAME_MAX];
    job_spec_t   spec;
    job_state_t  state;
    int64_t      submit_ms;        /* creation time: FIFO order and "older first" */
    int64_t      queued_since_ms;  /* last time it entered QUEUED: aging base */
    uint32_t     eff_prio;         /* PRIORITY: effective priority after aging */
    uint32_t     attempt;          /* 1-based; +1 only when rescued from a DEAD worker */
    int32_t      worker_id;        /* worker currently holding it, -1 if none */
    int32_t      migrated_from;    /* avoid this worker on next placement, -1 if none */
    int32_t      pid;              /* from W_JOB_STARTED, -1 if unknown */
    /* kill in flight (cancel / preempt / migrate) */
    bool          kill_pending;
    kill_reason_t kill_reason;
    char          kill_by[USERNAME_MAX];
    /* preemption (Section 10) */
    bool         preempt_hold;     /* true: don't schedule until held_by_job starts */
    uint32_t     held_by_job;
    /* binary (Section 13) */
    bool         is_bare;          /* bare PATH command: no transfer, no hash */
    char         name[256];        /* basename of path */
    char         hash[HASH_HEX_LEN + 1];  /* "" for bare commands */
    uint64_t     bin_size;
    /* latest checkpoint (Section 14), owned (malloc) by core.c */
    uint8_t     *ckpt;
    uint32_t     ckpt_len, ckpt_seq;   /* seq = how many checkpoints received so far */
    int64_t      ckpt_ms;
    /* telemetry & outcome */
    telemetry_t  tel;
    end_reason_t end_reason;
    int32_t      exit_code, term_signal;
    char         diagnosis[256];
    int64_t      start_ms, end_ms;
    /* cron (Section 12) */
    uint32_t     cron_id, cron_run;    /* 0 if not spawned by a template */
} job_t;

/* ---------- scheduler's worker record (owned by Track B's core.c) ---------- */
typedef struct {
    bool           used;
    int32_t        id;
    int            conn_id;          /* Track A connection id, -1 if none */
    bool           conn_open;
    worker_state_t state;
    char           hostname[64];
    uint32_t       cores, ram_mb, gpus;                 /* advertised (already clamped) */
    uint32_t       free_cores, free_ram_mb, free_gpus;  /* scheduler accounting */
    uint32_t       cpu_load;                            /* 0..100, last heartbeat */
    uint32_t       njobs;
    uint32_t       jobs[MAX_JOBS_PER_WORKER];           /* job ids holding resources here */
    uint32_t       missed;
    int64_t        last_hb_ms;
    uint32_t       reserved_for_job;                    /* preemption reservation, 0 = none */
    int            nhashes, hashes_cap;
    char         (*hashes)[HASH_HEX_LEN + 1];           /* binaries cached there (Section 13) */
} worker_t;

#endif /* OSN_TYPES_H */

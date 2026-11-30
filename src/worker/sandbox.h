/* Sandboxed job launch (spec §5A): fork, then in the child the five spec steps in
 * order, output redirection, and execvp. Setup failures in the child are reported
 * to the parent through a close-on-exec pipe. */
#ifndef OSN_SANDBOX_H
#define OSN_SANDBOX_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    uint32_t       job_id;
    const char    *cmd;        /* bare command (searched in PATH), or the file name if src_path != NULL */
    const char    *src_path;   /* cached binary to copy into the job dir as "./<cmd>", or NULL */
    uint32_t       ram_mb, time_s;   /* 0 = no limit (the scheduler always sends > 0) */
    bool           as_root;
    uid_t          nobody_uid;
    gid_t          nobody_gid;
    const uint8_t *ckpt;       /* C7: written to checkpoint/state before chown; NULL = none */
    uint32_t       ckpt_len;
} spawn_req_t;

/* Where the child was when setup failed. Order = order of the steps in the child. */
enum spawn_stage {
    ST_RMDIR, ST_MKDIR, ST_CHDIR, ST_COPY, ST_OUTPUT, ST_CKPTDIR, ST_CKPTWRITE, ST_CHOWN,
    ST_SETGROUPS, ST_SETGID, ST_SETUID, ST_VERIFY, ST_RLIMIT_CPU, ST_RLIMIT_AS,
    ST_RLIMIT_NPROC, ST_DUP2, ST_EXEC,
    ST_COUNT
};

/* What the child writes into the error pipe before _exit(126/127). */
typedef struct { int stage; int err; } spawn_err_t;

const char *spawn_stage_name(int stage);   /* "mkdir", "setuid", "exec", ... */

/* Fork and launch. Returns the child's pid (also its process-group id), or -1 if
 * fork() itself failed (errno set). On success *err_pipe_rd is the NON-BLOCKING
 * read end of the error pipe: read() == 0 (EOF) means execvp succeeded; a
 * spawn_err_t means setup failed. The caller closes it. */
pid_t sandbox_spawn(const spawn_req_t *r, int *err_pipe_rd);

/* Read the result from the error pipe once the child has exited (or exec'd).
 * Returns 1 and fills *e if the child reported a failure, 0 on EOF (exec
 * succeeded), -1 if nothing is available yet. */
int sandbox_read_err(int err_pipe_rd, spawn_err_t *e);

/* "/tmp/osn_job_<id>" into buf. */
void sandbox_job_dir(uint32_t job_id, char *buf, size_t n);

/* Recursively delete path (file or directory) without following symlinks.
 * Returns 0 if path is gone afterwards (also if it never existed), -1 otherwise. */
int rm_rf(const char *path);

#endif

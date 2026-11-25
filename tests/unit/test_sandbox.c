/* Unit tests for the sandboxed launch (src/worker/sandbox.c).
 *
 *   make test                       (as a normal user: privilege checks are skipped)
 *   sudo ./tests/unit/test_sandbox  (as root: also checks nobody, chown, NPROC)
 *
 * Run from the repo root: it uses tests/bin/<prog> (built by `make progs`, which
 * `make test` does automatically) via src_path, so PATH doesn't matter. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "check.h"
#include "sandbox.h"

static bool  g_root;
static uid_t g_nobody_uid;
static gid_t g_nobody_gid;

typedef struct {
    int         status;    /* waitpid status */
    int         err_rc;    /* sandbox_read_err: 1 = setup failure reported, 0 = exec ok */
    spawn_err_t err;
    char        out[16384];/* output.log */
    char        dir[64];
} run_t;

static void read_file(const char *path, char *buf, size_t n)
{
    buf[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return;
    ssize_t got = 0, r;
    while ((size_t)got < n - 1 && (r = read(fd, buf + got, n - 1 - (size_t)got)) > 0)
        got += r;
    buf[got] = '\0';
    close(fd);
}

static void prog(const char *name, char *out)
{
    char rel[256];
    snprintf(rel, sizeof rel, "tests/bin/%s", name);
    if (realpath(rel, out) == NULL) {
        fprintf(stderr, "cannot find %s: run from the repo root after `make progs`\n", rel);
        exit(2);
    }
}

static spawn_req_t req(uint32_t id, const char *cmd, const char *src, uint32_t time_s, uint32_t ram_mb)
{
    spawn_req_t r;
    memset(&r, 0, sizeof r);
    r.job_id = id;
    r.cmd = cmd;
    r.src_path = src;
    r.time_s = time_s;
    r.ram_mb = ram_mb;
    r.as_root = g_root;
    r.nobody_uid = g_nobody_uid;
    r.nobody_gid = g_nobody_gid;
    return r;
}

/* Spawn, wait for the child, collect the error pipe and output.log. */
static int run(const spawn_req_t *r, run_t *res)
{
    memset(res, 0, sizeof *res);
    sandbox_job_dir(r->job_id, res->dir, sizeof res->dir);
    int efd = -1;
    pid_t pid = sandbox_spawn(r, &efd);
    if (pid < 0)
        return -1;
    while (waitpid(pid, &res->status, 0) < 0 && errno == EINTR)
        ;
    res->err_rc = sandbox_read_err(efd, &res->err);
    close(efd);
    char path[128];
    snprintf(path, sizeof path, "%s/output.log", res->dir);
    read_file(path, res->out, sizeof res->out);
    return 0;
}

static bool exited(const run_t *r, int code)
{
    return WIFEXITED(r->status) && WEXITSTATUS(r->status) == code;
}

static uid_t owner(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 ? st.st_uid : (uid_t)-1;
}

int main(void)
{
    g_root = (geteuid() == 0);
    if (g_root) {
        struct passwd *pw = getpwnam("nobody");
        if (pw == NULL) {
            fprintf(stderr, "no 'nobody' user\n");
            return 1;
        }
        g_nobody_uid = pw->pw_uid;
        g_nobody_gid = pw->pw_gid;
    }
    char p_limits[PATH_MAX], p_hello[PATH_MAX], p_stderr[PATH_MAX], p_sleeper[PATH_MAX];
    char p_probe[PATH_MAX], p_forkmany[PATH_MAX];
    prog("print_limits", p_limits);
    prog("hello", p_hello);
    prog("stderr_only", p_stderr);
    prog("sleeper", p_sleeper);
    prog("write_probe", p_probe);
    prog("fork_many", p_forkmany);

    run_t r;
    char want[256];

    /* ---- stage names ---- */
    CHECK_EQ_STR(spawn_stage_name(ST_EXEC), "exec");
    CHECK_EQ_STR(spawn_stage_name(ST_SETUID), "setuid");
    CHECK_EQ_STR(spawn_stage_name(-1), "unknown");
    CHECK_EQ_STR(spawn_stage_name(ST_COUNT), "unknown");

    /* ---- print_limits from a "cached" binary: limits, cwd, env, files ---- */
    spawn_req_t q = req(990001, "print_limits", p_limits, 5, 256);
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 0));
    CHECK_EQ_INT(r.err_rc, 0);                                  /* EOF: exec succeeded */
    CHECK(strstr(r.out, "RLIMIT_CPU soft=5 hard=6\n") != NULL);
#ifdef __linux__
    CHECK(strstr(r.out, "RLIMIT_AS soft=268435456 hard=268435456\n") != NULL);
#endif
    CHECK(strstr(r.out, "osn_job_990001\n") != NULL);           /* cwd (macOS: /private/tmp/...) */
    CHECK(strstr(r.out, "OSN_CHECKPOINT_DIR=/tmp/osn_job_990001/checkpoint\n") != NULL);
    struct stat st;
    CHECK(stat("/tmp/osn_job_990001/print_limits", &st) == 0 && (st.st_mode & 0777) == 0755);
    CHECK(stat("/tmp/osn_job_990001/checkpoint", &st) == 0 && S_ISDIR(st.st_mode));
    if (g_root) {
        /* ---- root only: privileges dropped, NPROC set, everything owned by nobody ---- */
        snprintf(want, sizeof want, "uid=%d gid=%d\n", (int)g_nobody_uid, (int)g_nobody_gid);
        CHECK(strstr(r.out, want) != NULL);
        CHECK(strstr(r.out, "RLIMIT_NPROC soft=64 hard=64\n") != NULL);
        CHECK(owner("/tmp/osn_job_990001") == g_nobody_uid);
        CHECK(owner("/tmp/osn_job_990001/output.log") == g_nobody_uid);
        CHECK(owner("/tmp/osn_job_990001/checkpoint") == g_nobody_uid);
        CHECK(owner("/tmp/osn_job_990001/print_limits") == g_nobody_uid);
    }
    rm_rf("/tmp/osn_job_990001");

    /* ---- bare command not found: ST_EXEC + exit 127, reported through the pipe ---- */
    q = req(990002, "osn_no_such_command_c2", NULL, 5, 64);
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 127));
    CHECK_EQ_INT(r.err_rc, 1);
    CHECK_EQ_INT(r.err.stage, ST_EXEC);
    /* ENOENT normally. execvp returns EACCES instead if some PATH directory was
     * not searchable (as nobody, e.g. /root/bin in root's PATH). Both => 127. */
    CHECK(r.err.err == ENOENT || r.err.err == EACCES);
    rm_rf("/tmp/osn_job_990002");

    /* ---- bare command found through PATH ---- */
    setenv("PATH", "/usr/bin:/bin", 1);
    q = req(990003, "true", NULL, 5, 256);
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 0));
    CHECK_EQ_INT(r.err_rc, 0);
    rm_rf("/tmp/osn_job_990003");

    /* ---- setup failures: exit 126 and the stage ---- */
    q = req(990004, "x", "/nonexistent/osn_binary", 5, 64);
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 126));
    CHECK_EQ_INT(r.err_rc, 1);
    CHECK_EQ_INT(r.err.stage, ST_COPY);
    CHECK_EQ_INT(r.err.err, ENOENT);
    rm_rf("/tmp/osn_job_990004");

    q = req(990005, "../escape", p_hello, 5, 64);               /* cmd must be a plain file name */
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 126));
    CHECK_EQ_INT(r.err.stage, ST_COPY);
    CHECK_EQ_INT(r.err.err, EINVAL);
    rm_rf("/tmp/osn_job_990005");

    /* ---- stdout AND stderr both land in output.log ---- */
    q = req(990006, "stderr_only", p_stderr, 5, 64);
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 0));
    CHECK(strstr(r.out, "stderr line 1\n") != NULL);
    CHECK(strstr(r.out, "stderr line 3\n") != NULL);
    rm_rf("/tmp/osn_job_990006");

    /* ---- decision 20: a stale directory is removed first, without following symlinks ---- */
    char keep[64];
    snprintf(keep, sizeof keep, "/tmp/osn_c2_keep_%d", (int)getpid());
    int kf = open(keep, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(kf >= 0);
    if (kf >= 0)
        close(kf);
    rm_rf("/tmp/osn_job_990007");
    CHECK(mkdir("/tmp/osn_job_990007", 0755) == 0);
    CHECK(mkdir("/tmp/osn_job_990007/old", 0500) == 0);        /* read-only subdir: rm_rf must cope */
    CHECK(symlink(keep, "/tmp/osn_job_990007/link_to_outside") == 0);
    int sf = open("/tmp/osn_job_990007/output.log", O_WRONLY | O_CREAT, 0644);
    if (sf >= 0) {
        CHECK(write(sf, "STALE\n", 6) == 6);
        close(sf);
    }
    q = req(990007, "hello", p_hello, 5, 64);
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 0));
    CHECK(strstr(r.out, "Hello from job") != NULL);
    CHECK(strstr(r.out, "STALE") == NULL);
    CHECK(access("/tmp/osn_job_990007/old", F_OK) != 0);
    CHECK(access(keep, F_OK) == 0);                             /* symlink target untouched */
    unlink(keep);
    rm_rf("/tmp/osn_job_990007");

    /* ---- C7 hook: a checkpoint is placed before exec ---- */
    q = req(990008, "hello", p_hello, 5, 64);
    q.ckpt = (const uint8_t *)"7\n";
    q.ckpt_len = 2;
    CHECK_EQ_INT(run(&q, &r), 0);
    CHECK(exited(&r, 0));
    char ck[64];
    read_file("/tmp/osn_job_990008/checkpoint/state", ck, sizeof ck);
    CHECK_EQ_STR(ck, "7\n");
    if (g_root)
        CHECK(owner("/tmp/osn_job_990008/checkpoint/state") == g_nobody_uid);
    rm_rf("/tmp/osn_job_990008");

    /* ---- own process group: killpg reaches the job ---- */
    q = req(990009, "sleeper", p_sleeper, 30, 64);
    int efd = -1;
    pid_t pid = sandbox_spawn(&q, &efd);
    CHECK(pid > 0);
    if (pid > 0) {
        spawn_err_t e;
        int rc = -1;
        for (int i = 0; i < 200 && (rc = sandbox_read_err(efd, &e)) < 0; i++)
            usleep(10000);                                      /* wait for exec (EOF) */
        CHECK_EQ_INT(rc, 0);
        CHECK_EQ_INT((int)getpgid(pid), (int)pid);
        CHECK(getpgid(pid) != getpgrp());                       /* not in OUR group */
#ifdef __linux__
        if (g_root) {
            /* supplementary groups really dropped; real/effective/saved uid = nobody */
            char path[64], status[4096];
            snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
            read_file(path, status, sizeof status);
            const char *g = strstr(status, "\nGroups:");
            bool empty = (g != NULL);
            for (g = g ? g + 8 : NULL; g && *g && *g != '\n'; g++)
                if (*g != ' ' && *g != '\t')
                    empty = false;                              /* any digit = a group left */
            CHECK(empty);
            snprintf(want, sizeof want, "\nUid:\t%d\t%d\t%d\t", (int)g_nobody_uid, (int)g_nobody_uid,
                     (int)g_nobody_uid);
            CHECK(strstr(status, want) != NULL);
        }
#endif
        CHECK_EQ_INT(kill(-pid, SIGKILL), 0);                   /* = killpg(pid, SIGKILL) */
        int status = 0;
        CHECK_EQ_INT((int)waitpid(pid, &status, 0), (int)pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        close(efd);
    }
    rm_rf("/tmp/osn_job_990009");

    if (g_root) {
        /* ---- root only: the job can't write outside its directory ---- */
        q = req(990010, "write_probe", p_probe, 5, 64);
        CHECK_EQ_INT(run(&q, &r), 0);
        CHECK(exited(&r, 0));
        snprintf(want, sizeof want, "uid=%d euid=%d", (int)g_nobody_uid, (int)g_nobody_uid);
        CHECK(strstr(r.out, want) != NULL);
        CHECK(strstr(r.out, "/etc/osn_probe: Permission denied") != NULL);
#ifdef __linux__
        CHECK(strstr(r.out, "/root/osn_probe: Permission denied") != NULL);
#endif
        CHECK(strstr(r.out, "./osn_probe_in_job_dir: OK (created!)") != NULL);
        rm_rf("/tmp/osn_job_990010");

        /* ---- root only: RLIMIT_NPROC stops a fork bomb ---- */
        q = req(990011, "fork_many", p_forkmany, 10, 256);
        CHECK_EQ_INT(run(&q, &r), 0);
        CHECK(exited(&r, 0));
        int forked = -1;
        const char *f = strstr(r.out, "forked ");
        if (f)
            sscanf(f, "forked %d of 100", &forked);
        printf("fork_many under RLIMIT_NPROC=64: forked %d of 100\n", forked);
        CHECK(forked >= 0 && forked < 64);                      /* the job itself counts too */
        CHECK(strstr(r.out, "Resource temporarily unavailable") != NULL);
        rm_rf("/tmp/osn_job_990011");
    } else {
        printf("SKIP (run `sudo ./tests/unit/test_sandbox` for privilege checks)\n");
    }

    /* ---- rm_rf on something that doesn't exist is fine ---- */
    CHECK_EQ_INT(rm_rf("/tmp/osn_job_990099_never"), 0);

    return CHECK_SUMMARY();
}

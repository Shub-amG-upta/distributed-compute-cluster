/* Sandboxed job launch (spec §5A).
 *
 *   parent                                   child
 *   ------                                   -----
 *   rm_rf(/tmp/osn_job_<id>)  (decision 20)
 *   pipe() with FD_CLOEXEC on both ends
 *   fflush(stdout)
 *   fork() --------------------------------> setpgid(0,0), default signals, umask,
 *                                            every inherited fd >= 3 marked close-on-exec
 *   close(write end)                         step 1: mkdir, chdir, copy binary, output.log,
 *   setpgid(pid, pid)                                checkpoint/, chown everything to nobody
 *   return pid + read end                    step 2: setgroups, setgid, setuid, verify
 *                                            step 3: RLIMIT_CPU
 *                                            step 4: RLIMIT_AS
 *                                            step 5: RLIMIT_NPROC
 *                                            stdout/stderr -> output.log, stdin -> /dev/null
 *                                            execvp()  (success closes the pipe => parent sees EOF)
 *                                            failure: write {stage, errno}, _exit(126 or 127)
 *
 * The child runs between fork() and execvp() inside a copy of the worker. The
 * worker is single-threaded, so the child may call anything the parent could
 * (snprintf, setenv). In a multi-threaded program only async-signal-safe calls
 * would be allowed here, because another thread might have held a lock (e.g.
 * malloc's) at the moment of fork().
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "net.h"
#include "sandbox.h"
#include "types.h"

static const char *const g_stage_names[ST_COUNT] = {
    [ST_RMDIR] = "rmdir",           [ST_MKDIR] = "mkdir",
    [ST_CHDIR] = "chdir",           [ST_COPY] = "copy",
    [ST_OUTPUT] = "output.log",     [ST_CKPTDIR] = "checkpoint dir",
    [ST_CKPTWRITE] = "checkpoint write", [ST_CHOWN] = "chown",
    [ST_SETGROUPS] = "setgroups",   [ST_SETGID] = "setgid",
    [ST_SETUID] = "setuid",         [ST_VERIFY] = "verify privilege drop",
    [ST_RLIMIT_CPU] = "RLIMIT_CPU", [ST_RLIMIT_AS] = "RLIMIT_AS",
    [ST_RLIMIT_NPROC] = "RLIMIT_NPROC", [ST_DUP2] = "dup2",
    [ST_EXEC] = "exec",
};

const char *spawn_stage_name(int stage)
{
    if (stage < 0 || stage >= ST_COUNT)
        return "unknown";
    return g_stage_names[stage];
}

void sandbox_job_dir(uint32_t job_id, char *buf, size_t n)
{
    snprintf(buf, n, "/tmp/osn_job_%u", job_id);
}

/* ======================= rm_rf ======================= */

int rm_rf(const char *path)
{
    struct stat st;
    /* lstat, not stat: a symlink is removed itself, never followed. Otherwise a
     * job could plant "link -> /etc" in its directory and make the (root)
     * worker delete files outside it during cleanup. */
    if (lstat(path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path) == 0 || errno == ENOENT ? 0 : -1;

    /* A job may have made its own subdirectories read-only; we need write and
     * search permission on a directory to delete its entries. */
    if ((st.st_mode & 0700) != 0700)
        (void)chmod(path, st.st_mode | 0700);

    DIR *d = opendir(path);
    if (d == NULL)
        return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char child[OSN_PATH_MAX];
        if ((size_t)snprintf(child, sizeof child, "%s/%s", path, e->d_name) >= sizeof child) {
            errno = ENAMETOOLONG;
            rc = -1;
            continue;
        }
        if (rm_rf(child) < 0)
            rc = -1;
    }
    int saved = errno;
    closedir(d);
    errno = saved;
    if (rmdir(path) < 0 && errno != ENOENT)
        rc = -1;
    return rc;
}

/* ======================= child ======================= */

/* Report the failed stage to the parent and exit. _exit, not exit: exit() would
 * run the worker's atexit handlers and flush stdio buffers copied from the
 * parent (printing the worker's pending output twice). */
static void child_fail(int wfd, int stage, int err) __attribute__((noreturn));
static void child_fail(int wfd, int stage, int err)
{
    spawn_err_t e = { stage, err };
    ssize_t w = write(wfd, &e, sizeof e);   /* 8 bytes < PIPE_BUF: atomic */
    (void)w;
    _exit(stage == ST_EXEC ? 127 : 126);
}

static int write_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int copy_fd(int src, int dst)
{
    uint8_t buf[65536];
    for (;;) {
        ssize_t n = read(src, buf, sizeof buf);
        if (n == 0)
            return 0;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (write_all(dst, buf, (size_t)n) < 0)
            return -1;
    }
}

/* Set a limit, never asking for more than the current hard limit (raising a hard
 * limit needs privilege; lowering is always allowed). */
static int set_limit(int resource, rlim_t soft, rlim_t hard)
{
    struct rlimit cur;
    if (getrlimit(resource, &cur) == 0 && cur.rlim_max != RLIM_INFINITY && hard > cur.rlim_max)
        hard = cur.rlim_max;
    if (soft > hard)
        soft = hard;
    struct rlimit rl = { .rlim_cur = soft, .rlim_max = hard };
    return setrlimit(resource, &rl);
}

/* Mark every fd >= 3 close-on-exec, so the job inherits only stdin/stdout/stderr.
 * The worker's OWN fds are already FD_CLOEXEC, but the worker may itself have
 * inherited open fds from whatever started it (a shell, a test script), and
 * those would otherwise flow straight into every job — running as nobody, but
 * still holding e.g. a pipe or file the worker's parent opened. Marking instead
 * of closing keeps the error pipe usable until exec. */
static void cloexec_all_fds(void)
{
    /* /dev/fd lists the open fds (Linux: a link to /proc/self/fd; macOS: fdesc). */
    DIR *d = opendir("/dev/fd");
    if (d != NULL) {
        int self = dirfd(d);
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9')
                continue;
            int fd = atoi(e->d_name);
            if (fd > STDERR_FILENO && fd != self)
                set_cloexec(fd);
        }
        closedir(d);
        return;
    }
    /* Fallback: try every possible fd number (bounded, in case the limit is huge). */
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 65536)
        max = 65536;
    for (int fd = STDERR_FILENO + 1; fd < max; fd++)
        set_cloexec(fd);                       /* EBADF for closed fds: ignored */
}

static void child(const spawn_req_t *r, const char *dir, int wfd, int rm_err) __attribute__((noreturn));
static void child(const spawn_req_t *r, const char *dir, int wfd, int rm_err)
{
    /* ---- 0. process group, signals, umask ---- */
    /* Own process group (pgid = our pid), so the worker can killpg() the job AND
     * anything it forks, and so Ctrl+C in the worker's terminal (sent to the
     * terminal's foreground group) never reaches jobs directly. */
    setpgid(0, 0);
    /* Handlers are reset by execve automatically, but IGNORED signals stay
     * ignored across exec (the worker ignores SIGPIPE). Restore defaults so the
     * job behaves like a normally started program. */
    int sigs[] = { SIGINT, SIGTERM, SIGCHLD, SIGPIPE, SIGQUIT, SIGHUP };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
        signal(sigs[i], SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);   /* the signal mask is inherited across exec too */
    umask(022);
    cloexec_all_fds();

    /* ---- Spec step 1: own directory, chdir, files, chown to nobody ---- */
    if (rm_err != 0)
        child_fail(wfd, ST_RMDIR, rm_err);     /* parent could not delete a stale dir */
    if (mkdir(dir, 0755) < 0)
        child_fail(wfd, ST_MKDIR, errno);

    int src = -1;
    if (r->src_path != NULL) {
        /* The binary is copied in as "./<cmd>", so cmd must be a plain file name. */
        if (r->cmd[0] == '\0' || strchr(r->cmd, '/') != NULL ||
            strcmp(r->cmd, ".") == 0 || strcmp(r->cmd, "..") == 0)
            child_fail(wfd, ST_COPY, EINVAL);
        /* Open BEFORE chdir: src_path may be relative to the worker's cwd. */
        src = open(r->src_path, O_RDONLY | O_CLOEXEC);
        if (src < 0)
            child_fail(wfd, ST_COPY, errno);
    }
    if (chdir(dir) < 0)
        child_fail(wfd, ST_CHDIR, errno);
    if (src >= 0) {
        int dst = open(r->cmd, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
        if (dst < 0 || copy_fd(src, dst) < 0 || fchmod(dst, 0755) < 0)
            child_fail(wfd, ST_COPY, errno);
        close(dst);
        close(src);
    }
    /* Spec §5B: everything the job prints goes to this file. */
    int out = open("output.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0)
        child_fail(wfd, ST_OUTPUT, errno);
    if (mkdir("checkpoint", 0755) < 0)
        child_fail(wfd, ST_CKPTDIR, errno);
    if (r->ckpt != NULL) {
        /* C7: a checkpoint from an earlier attempt, placed before the job starts.
         * Before the chown below, while we are still root: the job (as nobody)
         * must own it to read it and to replace it with its own saves. */
        /* Written to state.tmp and rename()d, like the jobs do: the worker's
         * 500 ms poll (ckpt.c) may look at checkpoint/state at any moment and must
         * never read a half-written file. */
        int cf = open("checkpoint/state.tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (cf < 0 || write_all(cf, r->ckpt, r->ckpt_len) < 0)
            child_fail(wfd, ST_CKPTWRITE, errno);
        close(cf);
        if (rename("checkpoint/state.tmp", "checkpoint/state") < 0)
            child_fail(wfd, ST_CKPTWRITE, errno);
    }
    if (r->as_root) {
        /* Spec: "chown() the whole directory to the nobody user so the job process
         * can actually use its files". This must happen BEFORE step 2: once we
         * are nobody we are no longer allowed to give files away. */
        uid_t u = r->nobody_uid;
        gid_t g = r->nobody_gid;
        if (chown(dir, u, g) < 0 || fchown(out, u, g) < 0 || chown("checkpoint", u, g) < 0)
            child_fail(wfd, ST_CHOWN, errno);
        if (r->ckpt != NULL && chown("checkpoint/state", u, g) < 0)
            child_fail(wfd, ST_CHOWN, errno);
        if (r->src_path != NULL && chown(r->cmd, u, g) < 0)
            child_fail(wfd, ST_CHOWN, errno);
    }

    /* ---- Spec step 2: drop privileges (root only, decision 17) ---- */
    if (r->as_root) {
        /* Not in the spec's list, but needed: root's supplementary groups (e.g.
         * gid 0 "root", "wheel") survive setgid/setuid and would still grant
         * group access to their files. setgroups needs root, so it goes first. */
        if (setgroups(0, NULL) < 0)
            child_fail(wfd, ST_SETGROUPS, errno);
        /* setgid BEFORE setuid: changing the gid needs root. After setuid(nobody)
         * we are no longer root, setgid would fail, and the job would keep
         * root's group. */
        if (setgid(r->nobody_gid) < 0)
            child_fail(wfd, ST_SETGID, errno);
        /* As root, setuid sets the real, effective AND saved uid, so the drop is
         * permanent: there is no saved root uid to switch back to. */
        if (setuid(r->nobody_uid) < 0)
            child_fail(wfd, ST_SETUID, errno);
        /* Spec: "If the switch fails, don't run the job." Check it really stuck. */
        if (getuid() != r->nobody_uid || geteuid() != r->nobody_uid ||
            getgid() != r->nobody_gid || getegid() != r->nobody_gid)
            child_fail(wfd, ST_VERIFY, EPERM);
        if (setuid(0) == 0)                    /* must be impossible now */
            child_fail(wfd, ST_VERIFY, EPERM);
    }

    /* ---- Spec step 3: CPU time ---- */
    /* Soft limit: SIGXCPU at time_s seconds of CPU; hard limit one second later:
     * SIGKILL, in case the job catches or ignores SIGXCPU. This counts CPU time
     * only: a sleeping job never reaches it (C3 adds the wall-clock deadline). */
    if (r->time_s > 0 &&
        set_limit(RLIMIT_CPU, (rlim_t)r->time_s, (rlim_t)r->time_s + 1) < 0)
        child_fail(wfd, ST_RLIMIT_CPU, errno);

    /* ---- Spec step 4: address space ---- */
    /* RLIMIT_AS caps VIRTUAL memory (everything mapped, touched or not), so an
     * allocation beyond it fails with ENOMEM (malloc returns NULL). */
    if (r->ram_mb > 0) {
        rlim_t bytes = (rlim_t)r->ram_mb * 1024 * 1024;
        if (set_limit(RLIMIT_AS, bytes, bytes) < 0) {
#ifdef __APPLE__
            /* macOS does not enforce RLIMIT_AS (setting it may even fail);
             * C3 polls the job's resident size instead. */
#else
            child_fail(wfd, ST_RLIMIT_AS, errno);
#endif
        }
    }

    /* ---- Spec step 5: process count (root only, decision 17) ---- */
    /* Spec warning: RLIMIT_NPROC counts processes per USER, not per job. Every job
     * runs as nobody, so all jobs on this machine SHARE these 64 (plus any other
     * nobody processes). For a non-root worker it would count all of the
     * developer's own processes, so it is skipped then. */
    if (r->as_root && set_limit(RLIMIT_NPROC, NPROC_LIMIT, NPROC_LIMIT) < 0)
        child_fail(wfd, ST_RLIMIT_NPROC, errno);

    /* ---- Redirect: stdout + stderr -> output.log, stdin <- /dev/null ---- */
    /* Spec §5B: nothing the job prints may reach the worker's terminal. Both fds
     * share one open file (one offset), so lines from both land in order. */
    if (dup2(out, STDOUT_FILENO) < 0 || dup2(out, STDERR_FILENO) < 0)
        child_fail(wfd, ST_DUP2, errno);
    if (out > STDERR_FILENO)
        close(out);
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull < 0 || dup2(devnull, STDIN_FILENO) < 0)
        child_fail(wfd, ST_DUP2, errno);
    if (devnull > STDERR_FILENO)
        close(devnull);

    char ckdir[OSN_PATH_MAX];
    snprintf(ckdir, sizeof ckdir, "%s/checkpoint", dir);
    setenv("OSN_CHECKPOINT_DIR", ckdir, 1);

    /* ---- exec ---- */
    /* A path containing '/' is run as is; a bare name is searched in PATH. */
    char exe[OSN_PATH_MAX];
    if (r->src_path != NULL)
        snprintf(exe, sizeof exe, "./%s", r->cmd);
    else
        snprintf(exe, sizeof exe, "%s", r->cmd);
    char *argv[2] = { (char *)r->cmd, NULL };
    execvp(exe, argv);
    child_fail(wfd, ST_EXEC, errno);           /* only reached if exec failed */
}

/* ======================= parent ======================= */

pid_t sandbox_spawn(const spawn_req_t *r, int *err_pipe_rd)
{
    char dir[64];
    sandbox_job_dir(r->job_id, dir, sizeof dir);

    /* Decision 20: a directory with this name may be left over from an earlier
     * attempt of the same job (e.g. another worker on this machine that died).
     * If it can't be removed, the child reports ST_RMDIR. */
    int rm_err = 0;
    if (rm_rf(dir) < 0)
        rm_err = errno ? errno : EEXIST;

    /* The error pipe. FD_CLOEXEC on the write end is the whole trick: a
     * successful execvp closes it, so the parent's read() returns 0 (EOF). If
     * the write end did NOT close on exec, the job would hold it open and the
     * parent could never tell "exec worked" from "child still setting up".
     * FD_CLOEXEC on the read end keeps it out of every later job. pipe2(O_CLOEXEC)
     * would set it atomically; with pipe()+fcntl another THREAD could fork in
     * between, but the worker has only one thread, so this portable form is safe. */
    int p[2];
    if (pipe(p) < 0)
        return -1;
    if (set_cloexec(p[0]) < 0 || set_cloexec(p[1]) < 0 || set_nonblock(p[0]) < 0) {
        int e = errno;
        close(p[0]);
        close(p[1]);
        errno = e;
        return -1;
    }

    /* Anything still in stdout's buffer would be copied into the child and could
     * be printed twice. */
    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(p[0]);
        close(p[1]);
        errno = e;
        return -1;
    }
    if (pid == 0) {
        close(p[0]);
        child(r, dir, p[1], rm_err);           /* never returns */
    }

    close(p[1]);
    /* Also set the group from the parent side: otherwise, if the worker had to
     * killpg() the job before the child got to run setpgid(0,0), the group
     * would not exist yet. Whichever runs first wins; the other call is a
     * harmless no-op (or EACCES once the child has exec'd). */
    setpgid(pid, pid);
    *err_pipe_rd = p[0];
    return pid;
}

int sandbox_read_err(int fd, spawn_err_t *e)
{
    for (;;) {
        ssize_t n = read(fd, e, sizeof *e);
        if (n == (ssize_t)sizeof *e)
            return 1;
        if (n == 0)
            return 0;
        if (n < 0 && errno == EINTR)
            continue;
        if (n > 0) {                           /* torn write: cannot happen (8 < PIPE_BUF) */
            e->stage = -1;
            e->err = EIO;
            return 1;
        }
        return -1;                             /* EAGAIN: child has not exec'd or failed yet */
    }
}

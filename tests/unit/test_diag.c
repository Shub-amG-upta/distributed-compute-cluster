/* Unit tests for crash diagnosis (src/worker/diag.c), using REAL wait statuses:
 * each case forks a child that exits or dies the way a job would. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "check.h"
#include "diag.h"
#include "sandbox.h"

/* Status of a child that calls _exit(code). */
static int st_exit(int code)
{
    pid_t p = fork();
    if (p == 0)
        _exit(code);
    int st = 0;
    waitpid(p, &st, 0);
    return st;
}

/* Status of a child killed by sig (default action restored, no core file). */
static int st_signal(int sig)
{
    pid_t p = fork();
    if (p == 0) {
        struct rlimit no_core = { 0, 0 };
        setrlimit(RLIMIT_CORE, &no_core);
        signal(sig, SIG_DFL);
        sigset_t s;
        sigemptyset(&s);
        sigprocmask(SIG_SETMASK, &s, NULL);
        kill(getpid(), sig);
        pause();
        _exit(99);
    }
    int st = 0;
    waitpid(p, &st, 0);
    return st;
}

typedef struct {
    job_result_t result;
    end_reason_t reason;
    int          exit_code, term_signal;
    char         diag[256];
} out_t;

static out_t D(int st, bool timed_out, bool mem_killed, bool kill_sent, kill_reason_t kr,
               int stage, int err)
{
    out_t o;
    memset(&o, 0, sizeof o);
    diag_describe(st, timed_out, mem_killed, kill_sent, kr, stage, err, 10, 256,
                  &o.result, &o.reason, &o.exit_code, &o.term_signal, o.diag, sizeof o.diag);
    return o;
}
#define PLAIN(st) D((st), false, false, false, KILL_CANCEL, -1, 0)

int main(void)
{
    char want[256];
    out_t o;

    /* ---- normal exits ---- */
    o = PLAIN(st_exit(0));
    CHECK_EQ_INT(o.result, RESULT_COMPLETED);
    CHECK_EQ_INT(o.reason, END_EXITED);
    CHECK_EQ_STR(o.diag, "");
    CHECK_EQ_INT(o.exit_code, 0);
    CHECK_EQ_INT(o.term_signal, 0);

    o = PLAIN(st_exit(127));
    CHECK_EQ_INT(o.result, RESULT_FAILED);
    CHECK_EQ_INT(o.reason, END_EXEC_FAILED);
    CHECK_EQ_STR(o.diag, "Exited with code 127 (command not found)");   /* spec §5E, exactly */
    CHECK_EQ_INT(o.exit_code, 127);

    o = PLAIN(st_exit(3));
    CHECK_EQ_INT(o.result, RESULT_FAILED);
    CHECK_EQ_INT(o.reason, END_EXITED);
    CHECK_EQ_STR(o.diag, "Exited with code 3");
    CHECK_EQ_INT(o.exit_code, 3);

    /* ---- crashes: the spec's exact strings, with the real numbers ---- */
    o = PLAIN(st_signal(SIGSEGV));
    CHECK_EQ_INT(o.result, RESULT_FAILED);
    CHECK_EQ_INT(o.reason, END_SIGNALED);
    CHECK_EQ_INT(o.term_signal, SIGSEGV);
    CHECK_EQ_INT(o.exit_code, -1);
    snprintf(want, sizeof want, "Terminated by signal %d (SIGSEGV - Segmentation Fault)", SIGSEGV);
    CHECK_EQ_STR(o.diag, want);
    if (SIGSEGV == 11)
        CHECK_EQ_STR(o.diag, "Terminated by signal 11 (SIGSEGV - Segmentation Fault)");

    o = PLAIN(st_signal(SIGFPE));
    snprintf(want, sizeof want, "Terminated by signal %d (SIGFPE - Floating Point Exception)", SIGFPE);
    CHECK_EQ_STR(o.diag, want);
    if (SIGFPE == 8)
        CHECK_EQ_STR(o.diag, "Terminated by signal 8 (SIGFPE - Floating Point Exception)");

    struct { int sig; const char *text; } table[] = {
        { SIGABRT, "SIGABRT - Aborted" }, { SIGBUS, "SIGBUS - Bus Error" },
        { SIGILL, "SIGILL - Illegal Instruction" }, { SIGKILL, "SIGKILL - Killed" },
        { SIGTERM, "SIGTERM - Terminated" }, { SIGPIPE, "SIGPIPE - Broken Pipe" },
        { SIGINT, "SIGINT - Interrupt" }, { SIGXFSZ, "SIGXFSZ - File Size Limit Exceeded" },
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        o = PLAIN(st_signal(table[i].sig));
        snprintf(want, sizeof want, "Terminated by signal %d (%s)", table[i].sig, table[i].text);
        CHECK_EQ_STR(o.diag, want);
        CHECK_EQ_INT(o.reason, END_SIGNALED);
        CHECK_EQ_INT(o.term_signal, table[i].sig);
    }
    o = PLAIN(st_signal(SIGUSR1));
    snprintf(want, sizeof want, "Terminated by signal %d (Unknown signal)", SIGUSR1);
    CHECK_EQ_STR(o.diag, want);
    CHECK(diag_signal_abbrev(SIGUSR1) == NULL);
    CHECK_EQ_STR(diag_signal_abbrev(SIGSEGV), "SIGSEGV");

    /* ---- time limits: our wall-clock kill, or the kernel's SIGXCPU ---- */
    o = D(st_signal(SIGKILL), true, false, false, KILL_CANCEL, -1, 0);
    CHECK_EQ_INT(o.result, RESULT_FAILED);
    CHECK_EQ_INT(o.reason, END_TIMEOUT);
    CHECK_EQ_STR(o.diag, "Wall-clock timeout exceeded (10s limit)");     /* spec §5E, exactly */
    o = PLAIN(st_signal(SIGXCPU));
    CHECK_EQ_INT(o.reason, END_TIMEOUT);
    CHECK_EQ_STR(o.diag, "Wall-clock timeout exceeded (10s limit)");
    o = D(st_exit(0), true, false, false, KILL_CANCEL, -1, 0);          /* finished just in time */
    CHECK_EQ_INT(o.result, RESULT_COMPLETED);

    /* ---- macOS memory limit ---- */
    o = D(st_signal(SIGKILL), false, true, false, KILL_CANCEL, -1, 0);
    CHECK_EQ_INT(o.result, RESULT_FAILED);
    CHECK_EQ_INT(o.reason, END_MEMORY);
    CHECK_EQ_STR(o.diag, "Memory limit exceeded (256MB limit)");

    /* ---- kills the scheduler asked for (C4) ---- */
    o = D(st_signal(SIGKILL), false, false, true, KILL_CANCEL, -1, 0);
    CHECK_EQ_INT(o.result, RESULT_KILLED);
    CHECK_EQ_INT(o.reason, END_CANCELLED);
    CHECK_EQ_STR(o.diag, "Cancelled by request");
    o = D(st_signal(SIGKILL), false, false, true, KILL_PREEMPT, -1, 0);
    CHECK_EQ_INT(o.reason, END_PREEMPTED);
    CHECK_EQ_STR(o.diag, "Preempted");
    o = D(st_signal(SIGTERM), false, false, true, KILL_MIGRATE, -1, 0);
    CHECK_EQ_INT(o.reason, END_MIGRATED);
    CHECK_EQ_STR(o.diag, "Migrated");
    o = D(st_exit(3), false, false, true, KILL_MIGRATE, -1, 0);         /* exited from its SIGTERM handler */
    CHECK_EQ_INT(o.result, RESULT_KILLED);
    CHECK_EQ_INT(o.reason, END_MIGRATED);
    o = D(st_exit(0), false, false, true, KILL_MIGRATE, -1, 0);         /* saved on SIGTERM, exit(0) */
    CHECK_EQ_INT(o.result, RESULT_KILLED);
    CHECK_EQ_INT(o.reason, END_MIGRATED);
    o = D(st_exit(0), false, false, true, KILL_CANCEL, -1, 0);          /* finished before the kill landed */
    CHECK_EQ_INT(o.result, RESULT_COMPLETED);
    CHECK_EQ_INT(o.reason, END_EXITED);
    o = D(st_signal(SIGKILL), true, false, true, KILL_CANCEL, -1, 0);   /* kill beats timeout */
    CHECK_EQ_INT(o.reason, END_CANCELLED);

    /* ---- setup failures (from the error pipe) ---- */
    o = D(st_exit(126), false, false, false, KILL_CANCEL, ST_SETUID, EPERM);
    CHECK_EQ_INT(o.result, RESULT_FAILED);
    CHECK_EQ_INT(o.reason, END_SETUP_FAILED);
    snprintf(want, sizeof want, "Setup failed (setuid): %s", strerror(EPERM));
    CHECK_EQ_STR(o.diag, want);
    o = D(st_exit(126), false, false, true, KILL_CANCEL, ST_CHOWN, EPERM);  /* setup beats kill */
    CHECK_EQ_INT(o.reason, END_SETUP_FAILED);
    o = D(st_exit(127), false, false, false, KILL_CANCEL, ST_EXEC, ENOENT);  /* exec = command not found */
    CHECK_EQ_INT(o.reason, END_EXEC_FAILED);
    CHECK_EQ_STR(o.diag, "Exited with code 127 (command not found)");

    return CHECK_SUMMARY();
}

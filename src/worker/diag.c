/* Crash diagnosis (spec §5E). The strings must match the spec exactly:
 *   Exited with code 127 (command not found)
 *   Terminated by signal 11 (SIGSEGV - Segmentation Fault)
 *   Terminated by signal 8 (SIGFPE - Floating Point Exception)
 *   Wall-clock timeout exceeded (10s limit)
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "diag.h"
#include "sandbox.h"

/* Signal NUMBERS differ between Linux and macOS for some signals (SIGBUS is 7 on
 * Linux, 10 on macOS), so the table is keyed by the <signal.h> constants and the
 * number printed is always the real one. */
static const struct { int sig; const char *abbrev, *text; } g_sigs[] = {
    { SIGSEGV, "SIGSEGV", "Segmentation Fault" },
    { SIGFPE,  "SIGFPE",  "Floating Point Exception" },
    { SIGABRT, "SIGABRT", "Aborted" },
    { SIGBUS,  "SIGBUS",  "Bus Error" },
    { SIGILL,  "SIGILL",  "Illegal Instruction" },
    { SIGKILL, "SIGKILL", "Killed" },
    { SIGTERM, "SIGTERM", "Terminated" },
    { SIGPIPE, "SIGPIPE", "Broken Pipe" },
    { SIGINT,  "SIGINT",  "Interrupt" },
    { SIGXFSZ, "SIGXFSZ", "File Size Limit Exceeded" },
};

const char *diag_signal_abbrev(int sig)
{
    for (size_t i = 0; i < sizeof g_sigs / sizeof g_sigs[0]; i++)
        if (g_sigs[i].sig == sig)
            return g_sigs[i].abbrev;
    return NULL;
}

const char *diag_signal_text(int sig)
{
    for (size_t i = 0; i < sizeof g_sigs / sizeof g_sigs[0]; i++)
        if (g_sigs[i].sig == sig)
            return g_sigs[i].text;
    return NULL;
}

void diag_describe(int st, bool timed_out, bool mem_killed, bool kill_sent, kill_reason_t kr,
                   int setup_stage, int setup_errno, uint32_t time_s, uint32_t ram_mb,
                   job_result_t *result, end_reason_t *reason, int *exit_code, int *term_signal,
                   char *diag, size_t n)
{
    bool exited = WIFEXITED(st);
    bool signaled = WIFSIGNALED(st);
    int code = exited ? WEXITSTATUS(st) : -1;
    int sig = signaled ? WTERMSIG(st) : 0;
    /* A job that finished successfully just before our signal (kill, timeout,
     * memory) landed DID complete: report it as COMPLETED, not as killed. */
    bool clean_exit = exited && code == 0;

    *exit_code = code;
    *term_signal = sig;
    diag[0] = '\0';

    /* 1. The child never got to run the program (stage reported over the error
     *    pipe). ST_EXEC is NOT a setup failure: exit 127 below covers it. */
    if (setup_stage >= 0 && setup_stage != ST_EXEC) {
        *result = RESULT_FAILED;
        *reason = END_SETUP_FAILED;
        snprintf(diag, n, "Setup failed (%s): %s", spawn_stage_name(setup_stage), strerror(setup_errno));
        return;
    }

    /* 2. The scheduler asked us to kill it (C4: cancel / preempt / migrate).
     *    Cancel/preempt use SIGKILL, which can't be caught: an exit 0 then proves
     *    the job finished BEFORE the signal arrived, so it really COMPLETED.
     *    Migrate uses SIGTERM, which the job may catch to save a checkpoint and
     *    exit(0) (tests/progs/ckpt_counter does exactly that). That exit 0 is the
     *    graceful answer to our request, so it is always MIGRATED: reporting
     *    COMPLETED would make the scheduler drop a job that was only paused. */
    if (kill_sent && (!clean_exit || kr == KILL_MIGRATE)) {
        *result = RESULT_KILLED;
        switch (kr) {
        case KILL_PREEMPT: *reason = END_PREEMPTED; snprintf(diag, n, "Preempted"); break;
        case KILL_MIGRATE: *reason = END_MIGRATED;  snprintf(diag, n, "Migrated"); break;
        default:           *reason = END_CANCELLED; snprintf(diag, n, "Cancelled by request"); break;
        }
        return;
    }

    /* 3. Time limit: our wall-clock SIGKILL, or the kernel's SIGXCPU at the
     *    RLIMIT_CPU soft limit. Either way the job ran out of time. */
    if ((timed_out && !clean_exit) || (signaled && sig == SIGXCPU)) {
        *result = RESULT_FAILED;
        *reason = END_TIMEOUT;
        snprintf(diag, n, "Wall-clock timeout exceeded (%us limit)", time_s);
        return;
    }

    /* 4. macOS RSS limit (C3 polls it; Linux relies on RLIMIT_AS instead, where
     *    the job just sees malloc fail and exits by itself). */
    if (mem_killed && !clean_exit) {
        *result = RESULT_FAILED;
        *reason = END_MEMORY;
        snprintf(diag, n, "Memory limit exceeded (%uMB limit)", ram_mb);
        return;
    }

    /* 5. Normal exit. */
    if (exited) {
        if (code == 0) {
            *result = RESULT_COMPLETED;
            *reason = END_EXITED;
        } else if (code == 127) {
            /* 127 = execvp failed (by shell convention, "command not found"). */
            *result = RESULT_FAILED;
            *reason = END_EXEC_FAILED;
            snprintf(diag, n, "Exited with code 127 (command not found)");
        } else {
            *result = RESULT_FAILED;
            *reason = END_EXITED;
            snprintf(diag, n, "Exited with code %d", code);
        }
        return;
    }

    /* 6. Killed by a signal we did not send (crash, abort, someone's kill -9). */
    *result = RESULT_FAILED;
    *reason = END_SIGNALED;
    if (signaled) {
        const char *ab = diag_signal_abbrev(sig);
        if (ab != NULL)
            snprintf(diag, n, "Terminated by signal %d (%s - %s)", sig, ab, diag_signal_text(sig));
        else
            snprintf(diag, n, "Terminated by signal %d (Unknown signal)", sig);
        return;
    }
    snprintf(diag, n, "Ended with unknown wait status 0x%x", (unsigned)st);
}

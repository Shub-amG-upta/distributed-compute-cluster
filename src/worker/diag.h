/* Crash diagnosis (spec §5E): turn how a job ended into a result, an end reason
 * and a sentence a human can read. Pure functions: no I/O, unit-tested with real
 * wait statuses in tests/unit/test_diag.c. */
#ifndef OSN_DIAG_H
#define OSN_DIAG_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "types.h"

/* wait_status:  the status from wait4().
 * timed_out / mem_killed / kill_sent + kr:  the worker killed the job itself
 *               (wall-clock deadline, macOS RSS limit, S_KILL_JOB). Spec: "If the
 *               worker killed the job itself, it already knows the reason. Report
 *               that reason, not a signal number."
 * setup_stage / setup_errno:  from the error pipe (-1 = no setup failure).
 * Outputs: result, reason, exit_code (-1 if the job did not exit normally),
 *          term_signal (0 if no signal ended it), diag ("" for a clean exit 0). */
void diag_describe(int wait_status, bool timed_out, bool mem_killed, bool kill_sent, kill_reason_t kr,
                   int setup_stage, int setup_errno, uint32_t time_s, uint32_t ram_mb,
                   job_result_t *result, end_reason_t *reason, int *exit_code, int *term_signal,
                   char *diag, size_t n);

/* "SIGSEGV" / "Segmentation Fault" for the common signals; NULL if not in the table. */
const char *diag_signal_abbrev(int sig);
const char *diag_signal_text(int sig);

#endif

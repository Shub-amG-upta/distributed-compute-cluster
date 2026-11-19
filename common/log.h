/* The single central logging function required by spec §7.
 * Output format: "[HH:MM:SS] [SCHEDULER] message" or "[HH:MM:SS] [WORKER 1001] message". */
#ifndef OSN_LOG_H
#define OSN_LOG_H
#include <stdint.h>

void log_set_component(const char *tag);   /* "SCHEDULER" or "WORKER" */
void log_set_worker_id(int32_t id);        /* WORKER only; -1 = not registered yet -> "[WORKER]" */

void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Same format but with an explicit tag, e.g. log_tag("ERROR", "Job %u Failed. ...") */
void log_tag(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#endif

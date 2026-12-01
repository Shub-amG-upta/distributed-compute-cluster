/* Live per-job resource usage (spec §5D): RSS, page faults, CPU time of a RUNNING
 * process. getrusage(RUSAGE_CHILDREN) can't do this: it only covers children that
 * have already exited and been waited for. So read the kernel's per-process
 * accounting instead: /proc on Linux, proc_pidinfo() on macOS. */
#ifndef OSN_TELEMETRY_H
#define OSN_TELEMETRY_H
#include <sys/types.h>
#include "types.h"
#include "wjobs.h"

/* Fill t->rss_kb, minflt, majflt, cpu_ms (and peak_rss_kb where the OS keeps one,
 * else 0) for pid. Returns 0, or -1 if the process is gone or already a zombie. */
int  telemetry_read(pid_t pid, telemetry_t *t);

/* Called from monitor_tick for RUNNING jobs: read, store in w->tel, and keep
 * w->tel.peak_rss_kb as a running maximum. A failed read keeps the last sample. */
void telemetry_sample(wjob_t *w);

#endif

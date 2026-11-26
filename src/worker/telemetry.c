/* Live telemetry. C3: stub so monitor.c can call it now; C4 fills it in. */
#include "telemetry.h"

void telemetry_sample(wjob_t *w)
{
    /* STUB: C4 (/proc/<pid>/stat + statm on Linux, proc_pidinfo on macOS) */
    (void)w;
}

/* Live per-job resource usage (spec §5D). C4 implements it. */
#ifndef OSN_TELEMETRY_H
#define OSN_TELEMETRY_H
#include "wjobs.h"

void telemetry_sample(wjob_t *w);   /* C4: read RSS, faults, CPU into w->tel */

#endif

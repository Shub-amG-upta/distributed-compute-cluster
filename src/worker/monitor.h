/* The worker's 500 ms tick: output tailing, deadlines, telemetry, checkpoints. */
#ifndef OSN_MONITOR_H
#define OSN_MONITOR_H
#include <stdint.h>

void monitor_tick(int64_t now);   /* called every WORKER_TICK_MS by main.c */

#endif

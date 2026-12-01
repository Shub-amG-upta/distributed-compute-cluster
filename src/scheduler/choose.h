/* choose.h — worker choice (tiebreak) and per-worker cached-binary sets (B3). */
#ifndef OSN_CHOOSE_H
#define OSN_CHOOSE_H
#include <stdbool.h>
#include <stddef.h>
#include "sched_api.h"

void      choose_reset(void);       /* called by sched_init: forget per-job miss counts */
void      choose_job_placed(uint32_t job_id); /* new placement: its cache-miss count restarts */
/* Pick one of cands[0..n-1] (all already qualify). why receives
 * "<runner-up id>: <reason>", or "" when n == 1. */
worker_t *choose_worker(job_t *j, worker_t **cands, int n, char *why, size_t whylen);

/* The scheduler's (possibly stale) belief about each worker's cache/ folder. */
bool worker_has_hash(const worker_t *w, const char *hash);
void worker_add_hash(worker_t *w, const char *hash);
void worker_remove_hash(worker_t *w, const char *hash);
void worker_clear_hashes(worker_t *w);

/* sched_worker_cache_inventory / sched_worker_cache_miss are defined in choose.c. */
#endif

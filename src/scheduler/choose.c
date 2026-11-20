/* choose.c — worker choice and per-worker cached-binary sets.
 * B1 PLACEHOLDER: replaced in B3. */
#include "choose.h"
#include "util.h"

void choose_reset(void)
{
    /* PLACEHOLDER: replaced in B3 (per-job cache-miss counters) */
}

worker_t *choose_worker(job_t *j, worker_t **cands, int n, char *why, size_t whylen)
{
    /* PLACEHOLDER: replaced in B3 (idle > cached > CPU > fewer jobs > lower id) */
    if (why != NULL && whylen > 0)
        why[0] = '\0';
    return n > 0 ? cands[0] : NULL;
}

bool worker_has_hash(const worker_t *w, const char *hash)
{
    /* PLACEHOLDER: replaced in B3 */
    return false;
}

void worker_add_hash(worker_t *w, const char *hash) { /* PLACEHOLDER: replaced in B3 */ }
void worker_remove_hash(worker_t *w, const char *hash) { /* PLACEHOLDER: replaced in B3 */ }
void worker_clear_hashes(worker_t *w) { /* PLACEHOLDER: replaced in B3 */ }

void sched_worker_cache_inventory(int32_t wid, const m_cache_inv_t *inv)
{
    /* PLACEHOLDER: replaced in B3 */
}

void sched_worker_cache_miss(int32_t wid, uint32_t job_id, const char *hash)
{
    /* PLACEHOLDER: replaced in B3 */
}

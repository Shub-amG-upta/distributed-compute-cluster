/* quota.c — fair-share user quotas.
 * B1 PLACEHOLDER: replaced in B6. */
#include "quota.h"

void quota_reset(void) { /* PLACEHOLDER: replaced in B6 (logged skip pairs) */ }
void quota_pass_begin(int64_t now) { /* PLACEHOLDER: replaced in B6 */ }
void quota_set_order(job_t **order, int n) { /* PLACEHOLDER: replaced in B6 */ }

bool quota_should_skip(job_t *j)
{
    /* PLACEHOLDER: replaced in B6 */
    return false;
}

void quota_on_job_started(job_t *j) { /* PLACEHOLDER: replaced in B6 */ }
void quota_on_job_state(job_t *j, job_state_t from, job_state_t to) { /* PLACEHOLDER: replaced in B6 */ }

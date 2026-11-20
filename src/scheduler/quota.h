/* quota.h — fair-share user quotas (B6). */
#ifndef OSN_QUOTA_H
#define OSN_QUOTA_H
#include <stdbool.h>
#include <stdint.h>
#include "sched_api.h"

void quota_reset(void);                              /* called by sched_init */
void quota_pass_begin(int64_t now);                  /* snapshot held cores per user */
void quota_set_order(job_t **order, int n);          /* this pass's sorted job order */
bool quota_should_skip(job_t *j);                    /* Order step 2 */
void quota_on_job_started(job_t *j);                 /* held[user] += cores mid-pass */
void quota_on_job_state(job_t *j, job_state_t from, job_state_t to);
#endif

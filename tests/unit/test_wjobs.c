/* Unit tests for the worker job table (src/worker/wjobs.c). */
#include <stdlib.h>
#include "check.h"
#include "wjobs.h"

int main(void)
{
    CHECK_EQ_INT(wjob_count_active(), 0);
    CHECK(wjob_find(1) == NULL);
    CHECK(wjob_find_pid(123) == NULL);
    CHECK(wjob_find_pid(-1) == NULL);

    /* a fresh slot has "nothing open" defaults */
    wjob_t *a = wjob_alloc(1);
    CHECK(a != NULL);
    CHECK(a->used);
    CHECK_EQ_INT(a->job_id, 1);
    CHECK_EQ_INT(a->phase, WJ_FREE);
    CHECK_EQ_INT(a->pid, -1);
    CHECK_EQ_INT(a->out_fd, -1);
    CHECK_EQ_INT(a->err_pipe, -1);
    CHECK_EQ_INT(a->setup_stage, -1);
    CHECK(a->pending_ckpt == NULL);
    CHECK_EQ_INT(wjob_count_active(), 1);

    /* the same job id can't be in the table twice */
    CHECK(wjob_alloc(1) == NULL);
    CHECK_EQ_INT(wjob_count_active(), 1);

    wjob_t *b = wjob_alloc(2);
    CHECK(b != NULL && b != a);
    b->pid = 4242;
    CHECK(wjob_find(2) == b);
    CHECK(wjob_find_pid(4242) == b);
    CHECK(wjob_find_pid(4243) == NULL);

    /* free releases the slot, owned memory, and the id */
    b->pending_ckpt = malloc(16);      /* freed by wjob_free (checked by ASan/valgrind runs) */
    b->pending_ckpt_len = 16;
    wjob_free(b);
    CHECK(wjob_find(2) == NULL);
    CHECK(wjob_find_pid(4242) == NULL);
    CHECK_EQ_INT(wjob_count_active(), 1);
    wjob_free(b);                      /* double free of a slot is harmless */
    wjob_free(NULL);
    CHECK_EQ_INT(wjob_count_active(), 1);

    /* fill the table: exactly MAX_JOBS_PER_WORKER slots */
    int got = 1;                       /* job 1 is still in */
    for (uint32_t id = 100; id < 100 + 2 * MAX_JOBS_PER_WORKER; id++)
        if (wjob_alloc(id) != NULL)
            got++;
    CHECK_EQ_INT(got, MAX_JOBS_PER_WORKER);
    CHECK_EQ_INT(wjob_count_active(), MAX_JOBS_PER_WORKER);
    CHECK(wjob_alloc(9999) == NULL);

    /* iteration visits every used slot once, and freeing inside the loop is safe */
    int it = 0, seen = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL) {
        seen++;
        if (w->job_id % 2 == 0)
            wjob_free(w);
    }
    CHECK_EQ_INT(seen, MAX_JOBS_PER_WORKER);
    it = 0;
    seen = 0;
    while ((w = wjob_next(&it)) != NULL) {
        CHECK(w->job_id % 2 == 1);
        seen++;
    }
    CHECK_EQ_INT(seen, wjob_count_active());

    /* a freed slot can be reused */
    CHECK(wjob_alloc(9999) != NULL);

    return CHECK_SUMMARY();
}

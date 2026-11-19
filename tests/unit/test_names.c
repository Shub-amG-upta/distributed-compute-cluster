#include "check.h"
#include "names.h"

int main(void)
{
    CHECK_EQ_STR(job_state_name(JOB_WAITING), "WAITING");
    CHECK_EQ_STR(job_state_name(JOB_QUEUED), "QUEUED");
    CHECK_EQ_STR(job_state_name(JOB_RUNNING), "RUNNING");
    CHECK_EQ_STR(job_state_name(JOB_COMPLETED), "COMPLETED");
    CHECK_EQ_STR(job_state_name(JOB_FAILED), "FAILED");
    CHECK_EQ_STR(job_state_name(JOB_CANCELLED), "CANCELLED");
    CHECK_EQ_STR(job_state_name(JOB_LOST), "LOST");
    CHECK_EQ_STR(job_state_name(JOB_FAILED_PERMANENT), "FAILED_PERMANENT");

    CHECK_EQ_STR(worker_state_name(W_ALIVE), "ALIVE");
    CHECK_EQ_STR(worker_state_name(W_SUSPECTED), "SUSPECTED");
    CHECK_EQ_STR(worker_state_name(W_DEAD), "DEAD");
    CHECK_EQ_STR(worker_state_name(W_DRAINING), "DRAINING");
    CHECK_EQ_STR(worker_state_name(W_GONE), "GONE");

    CHECK_EQ_STR(end_reason_name(END_TIMEOUT), "TIMEOUT");
    CHECK_EQ_STR(end_reason_name(END_EXEC_FAILED), "EXEC_FAILED");
    CHECK_EQ_STR(end_reason_name(END_MIGRATED), "MIGRATED");

    CHECK_EQ_STR(algo_name(ALGO_FIFO), "FIFO");
    CHECK_EQ_STR(algo_name(ALGO_PRIORITY), "PRIORITY");
    CHECK_EQ_STR(kill_reason_name(KILL_MIGRATE), "MIGRATE");

    CHECK(job_state_is_terminal(JOB_COMPLETED));
    CHECK(job_state_is_terminal(JOB_FAILED));
    CHECK(job_state_is_terminal(JOB_CANCELLED));
    CHECK(job_state_is_terminal(JOB_FAILED_PERMANENT));
    CHECK(!job_state_is_terminal(JOB_WAITING));
    CHECK(!job_state_is_terminal(JOB_QUEUED));
    CHECK(!job_state_is_terminal(JOB_RUNNING));
    CHECK(!job_state_is_terminal(JOB_LOST));

    return CHECK_SUMMARY();
}

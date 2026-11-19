#include "names.h"

const char *job_state_name(job_state_t s)
{
    switch (s) {
    case JOB_WAITING:          return "WAITING";
    case JOB_QUEUED:           return "QUEUED";
    case JOB_RUNNING:          return "RUNNING";
    case JOB_COMPLETED:        return "COMPLETED";
    case JOB_FAILED:           return "FAILED";
    case JOB_CANCELLED:        return "CANCELLED";
    case JOB_LOST:             return "LOST";
    case JOB_FAILED_PERMANENT: return "FAILED_PERMANENT";
    }
    return "UNKNOWN";
}

const char *worker_state_name(worker_state_t s)
{
    switch (s) {
    case W_ALIVE:     return "ALIVE";
    case W_SUSPECTED: return "SUSPECTED";
    case W_DEAD:      return "DEAD";
    case W_DRAINING:  return "DRAINING";
    case W_GONE:      return "GONE";
    }
    return "UNKNOWN";
}

const char *end_reason_name(end_reason_t r)
{
    switch (r) {
    case END_NONE:         return "NONE";
    case END_EXITED:       return "EXITED";
    case END_SIGNALED:     return "SIGNALED";
    case END_TIMEOUT:      return "TIMEOUT";
    case END_MEMORY:       return "MEMORY";
    case END_CANCELLED:    return "CANCELLED";
    case END_PREEMPTED:    return "PREEMPTED";
    case END_MIGRATED:     return "MIGRATED";
    case END_EXEC_FAILED:  return "EXEC_FAILED";
    case END_SETUP_FAILED: return "SETUP_FAILED";
    }
    return "UNKNOWN";
}

const char *algo_name(sched_algo_t a)
{
    switch (a) {
    case ALGO_FIFO:     return "FIFO";
    case ALGO_PRIORITY: return "PRIORITY";
    }
    return "UNKNOWN";
}

const char *kill_reason_name(kill_reason_t k)
{
    switch (k) {
    case KILL_CANCEL:  return "CANCEL";
    case KILL_PREEMPT: return "PREEMPT";
    case KILL_MIGRATE: return "MIGRATE";
    }
    return "UNKNOWN";
}

bool job_state_is_terminal(job_state_t s)
{
    return s == JOB_COMPLETED || s == JOB_FAILED ||
           s == JOB_CANCELLED || s == JOB_FAILED_PERMANENT;
}

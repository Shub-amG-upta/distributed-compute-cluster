/* out_stub.h — fake Track A for Track B unit tests.
 * Implements the five out_* functions of sched_api.h Part 2 by RECORDING each
 * call, so tests can assert "the scheduler asked to start Job 3 on Worker 1002"
 * without any sockets. Link it instead of server.c/clients.c. */
#ifndef OSN_OUT_STUB_H
#define OSN_OUT_STUB_H
#include <stdbool.h>
#include <stdint.h>
#include "sched_api.h"

#define OUT_STUB_MAX        8192
#define OUT_STUB_MAX_EVENTS 1024

typedef struct { int32_t wid; uint32_t job_id; bool has_binary; uint32_t ckpt_len; uint32_t attempt; } out_stub_start_t;
typedef struct { int32_t wid; uint32_t job_id; kill_reason_t why; } out_stub_kill_t;
typedef struct { char user[USERNAME_MAX]; char text[1024]; } out_stub_event_t;
typedef struct { uint32_t job_id; job_state_t from, to; } out_stub_change_t;

/* Counters count EVERY call; arrays keep the first OUT_STUB_MAX(_EVENTS). */
extern out_stub_start_t  out_stub_starts[OUT_STUB_MAX];
extern int               out_stub_nstarts;
extern out_stub_kill_t   out_stub_kills[OUT_STUB_MAX];
extern int               out_stub_nkills;
extern int32_t           out_stub_disconnects[OUT_STUB_MAX];
extern int               out_stub_ndisconnects;
extern out_stub_event_t  out_stub_events[OUT_STUB_MAX_EVENTS];
extern int               out_stub_nevents;
extern out_stub_change_t out_stub_changes[OUT_STUB_MAX];
extern int               out_stub_nchanges;

void out_stub_reset(void);
/* Index of the first recorded event whose text contains substr, or -1. */
int  out_stub_find_event(const char *substr);
/* Number of recorded events whose text contains substr. */
int  out_stub_count_events(const char *substr);
/* Index of the first recorded state change of job_id from -> to, or -1. */
int  out_stub_find_change(uint32_t job_id, job_state_t from, job_state_t to);

#endif

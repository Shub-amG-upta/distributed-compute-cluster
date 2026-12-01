/* Graceful draining (spec §9): "drain" on stdin or Ctrl+C (SIGINT). */
#ifndef OSN_DRAIN_H
#define OSN_DRAIN_H
#include <stdbool.h>

/* First call: start draining (log, send W_DRAIN). Later calls: log "Already
 * draining (%d active jobs)." (decision 16). Disconnected with no jobs: exit 0. */
void drain_request(void);

bool drain_active(void);

/* Called by main.c on every loop iteration. When draining and every job has
 * finished AND its report has left the tx buffer: log, send W_BYE{BYE_DRAINED},
 * flush it, close, exit(0). Otherwise returns. */
void drain_check(void);

#endif

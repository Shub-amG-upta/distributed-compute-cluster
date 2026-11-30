/* Graceful draining (spec §9): "drain" on stdin or Ctrl+C (SIGINT). */
#ifndef OSN_DRAIN_H
#define OSN_DRAIN_H

void drain_request(void);   /* C5 */

#endif

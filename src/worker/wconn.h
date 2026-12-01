/* The worker's single connection to the scheduler: find it, connect, register,
 * queue outgoing frames, and tear down on disconnect.
 *
 * Lifecycle:
 *   wconn_find_and_connect()  -> blocking TCP fd (kept inside this module)
 *   wconn_register()          -> W_REGISTER / S_REGISTER_ACK / W_CACHE_INV,
 *                                then the fd becomes non-blocking inside a conn_t
 *   wconn_send() ...          -> frames queued; main.c's poll loop flushes them
 *   wconn_on_disconnect()     -> log, kill jobs silently, forget our id, close
 */
#ifndef OSN_WCONN_H
#define OSN_WCONN_H
#include <stdbool.h>
#include <stdint.h>
#include "wire.h"

/* Spec §2B startup sequence, also used on EVERY reconnect attempt (§2C):
 * UDP discovery first (3 attempts x 2 s), then the command-line fallback.
 * Logs each outcome, then "Connecting to scheduler at %s:%u..." and connects
 * with a 3 s timeout. Returns 0 on success, -1 on failure (reason logged).
 * at_startup: if discovery fails and there is no fallback, exit(1) (spec §2B);
 * on a reconnect it just returns -1 and the caller retries. */
int  wconn_find_and_connect(bool at_startup);

/* Blocking registration on the fd from wconn_find_and_connect().
 * Waits at most 5 s for S_REGISTER_ACK. On success: our id is set in the log
 * prefix, the success lines are logged, W_CACHE_INV is queued, the socket is
 * switched to non-blocking and wrapped in a conn_t. Returns the worker id, or -1
 * (the connection is closed on failure). */
int32_t wconn_register(void);

/* Encode + append a frame to the outgoing buffer (msg_queue). Returns 0, or -1
 * if not connected / encoding failed. main.c's loop does the actual write. */
int  wconn_send(uint16_t type, const void *msg);

bool    wconn_connected(void);
int32_t wconn_worker_id(void);   /* -1 while not registered */
conn_t *wconn_conn(void);        /* the live conn_t (for poll / fill / frame / flush), NULL if none */

/* Spec §2B: "If a worker loses its connection, it kills its running jobs and
 * registers again as a new worker with a new ID." This does the first half:
 * logs the loss, kills all jobs WITHOUT reporting them, drops our id from the log
 * prefix, closes the socket. main.c then runs the reconnect loop. */
void wconn_on_disconnect(void);

/* Close without the "Lost connection" handling (used at shutdown). */
void wconn_close(void);

/* Blocking: write out everything queued, for at most timeout_ms. Used once, for
 * the final W_BYE before exiting. Returns 0 if everything was sent. */
int  wconn_flush_blocking(int timeout_ms);

#endif

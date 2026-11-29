/* The scheduler's network layer: one thread, one poll() loop (Track A, A2).
 *
 * Connections are named by a conn id: a positive int handed out in increasing
 * order and never reused, so a stale id held by another module can never point
 * at somebody else's connection. Every function here runs on the event-loop
 * thread and never blocks.
 */
#ifndef OSN_SERVER_H
#define OSN_SERVER_H
#include <stddef.h>
#include <stdint.h>

#define SERVER_MAX_CONNS 1024   /* connection table size (workers + clients + not-yet-identified) */

/* Runs the scheduler until SIGINT/SIGTERM. Returns the process exit code. */
int    server_run(uint16_t tcp_port, uint16_t disc_port);

/* Queue a message (struct for `type`, see protocol.h) on a connection.
 * It is written out when poll() says the socket is writable. -1 if the
 * connection is gone or the message cannot be encoded. */
int    server_send(int conn_id, uint16_t type, const void *msg);

/* Same, for a payload that is already encoded. */
int    server_send_frame(int conn_id, uint16_t type, const void *payload, uint32_t len);

/* Bytes still waiting in that connection's output buffer (0 if gone). */
size_t server_pending(int conn_id);

/* Connection id of worker wid, or -1 if it has no open connection. */
int    server_worker_conn(int32_t wid);

/* "ip:port" of the peer, or "?" if the connection is gone. */
const char *server_peer(int conn_id);

/* Close now, with role cleanup (sched_worker_conn_closed / clients_on_close). */
void   server_close(int conn_id);

/* Log "Protocol error from <peer>; closing (<why>)" and close with role cleanup. */
void   server_protocol_error(int conn_id, const char *why);

#endif /* OSN_SERVER_H */

#ifndef OSN_DISCOVERY_H
#define OSN_DISCOVERY_H
/*
 * UDP scheduler discovery (spec §2C, docs/00-base.md §7.5 and decision 19).
 *
 *   request  (worker/client -> broadcast): "OSN_DISCOVER 1 worker" | "OSN_DISCOVER 1 client"
 *   reply    (scheduler -> requester):     "OSN_SCHEDULER 1 <tcp_port>"
 *
 * The reply carries only the TCP port: the scheduler's IP is the source address
 * of the reply datagram, which recvfrom() hands us for free.
 */
#include <stdint.h>

/* Responder side (scheduler). Returns a bound, non-blocking, close-on-exec UDP
 * socket on INADDR_ANY:udp_port, or -1 (a message is printed to stderr). */
int  discovery_responder_open(uint16_t udp_port);

/* Answer every datagram currently queued on fd, then return. Never blocks:
 * call it whenever poll() reports fd readable. Malformed datagrams are ignored. */
void discovery_responder_handle(int fd, uint16_t tcp_port);

/* Requester side (worker/client). Blocking: DISCOVERY_ATTEMPTS attempts, each
 * waiting up to DISCOVERY_TIMEOUT_MS. role is "worker" or "client".
 * On success writes the scheduler IP to ip_out and its TCP port to *port_out
 * and returns 0; returns -1 if nobody answered. Does not log. */
int  discovery_find(uint16_t udp_port, const char *role, char ip_out[64], uint16_t *port_out);

#endif /* OSN_DISCOVERY_H */

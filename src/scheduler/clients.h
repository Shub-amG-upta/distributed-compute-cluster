/* Client sessions on the scheduler (Track A). A2: minimal (login only);
 * A3 adds every command handler. */
#ifndef OSN_CLIENTS_H
#define OSN_CLIENTS_H
#include <stdint.h>

/* A frame from a connection whose role is CLIENT (the first one is C_HELLO). */
void clients_on_frame(int conn_id, uint16_t type, const uint8_t *p, uint32_t len);

/* The connection is closing: drop its session. */
void clients_on_close(int conn_id);

#endif /* OSN_CLIENTS_H */

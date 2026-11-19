/* Encode/decode of every protocol message (field order: docs/00-base.md §7.4). */
#ifndef OSN_MSG_H
#define OSN_MSG_H
#include "protocol.h"
#include "wire.h"

/* Encode message struct m (of the struct type matching `type`) into out (appended).
 * m may be NULL for empty-payload types. Returns 0, or -1 on unknown type/bad field. */
int msg_encode(uint16_t type, const void *m, wbuf_t *out);

/* Decode a payload into the struct for `type`. Fails (-1) on short input, a string
 * longer than its buffer, an array count above capacity, or leftover bytes.
 * blob fields point INTO p (zero-copy). m_out may be NULL for empty-payload types. */
int msg_decode(uint16_t type, const uint8_t *p, uint32_t len, void *m_out);

int msg_queue(conn_t *c, uint16_t type, const void *m);       /* encode + conn_send */
int msg_send_blocking(int fd, uint16_t type, const void *m);  /* encode + frame_write_all */

const char *msg_type_name(uint16_t type);                     /* "W_REGISTER" ... or "UNKNOWN" */

#endif

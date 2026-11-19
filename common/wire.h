/* Byte-level encoding (big-endian) and TCP framing. See docs/00-base.md §7.1-7.2 and §8.
 *
 * Frame on the wire:  u32 payload_len | u16 type | u16 version | payload
 */
#ifndef OSN_WIRE_H
#define OSN_WIRE_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* ---------- write buffer: grows as needed; err is set on overflow of a field ---------- */
typedef struct { uint8_t *buf; size_t len, cap; int err; } wbuf_t;
void wb_init(wbuf_t *w);
void wb_free(wbuf_t *w);
void wb_reset(wbuf_t *w);                       /* len = 0, err = 0, keeps memory */
void wb_u8(wbuf_t *w, uint8_t v);
void wb_u16(wbuf_t *w, uint16_t v);
void wb_u32(wbuf_t *w, uint32_t v);
void wb_u64(wbuf_t *w, uint64_t v);
void wb_i32(wbuf_t *w, int32_t v);
void wb_i64(wbuf_t *w, int64_t v);
void wb_str(wbuf_t *w, const char *s);          /* u16 len + bytes; err if > 65535 */
void wb_blob(wbuf_t *w, const void *p, uint32_t n); /* u32 len + bytes */

/* ---------- read buffer over a payload; err is set on any short/invalid read ---------- */
typedef struct { const uint8_t *p; size_t len, off; int err; } rbuf_t;
void     rb_init(rbuf_t *r, const uint8_t *p, size_t len);
uint8_t  rb_u8(rbuf_t *r);
uint16_t rb_u16(rbuf_t *r);
uint32_t rb_u32(rbuf_t *r);
uint64_t rb_u64(rbuf_t *r);
int32_t  rb_i32(rbuf_t *r);
int64_t  rb_i64(rbuf_t *r);
int      rb_str(rbuf_t *r, char *out, size_t outsz);   /* 0 ok, -1 short or too long */
int      rb_blob(rbuf_t *r, const uint8_t **p, uint32_t *n); /* zero-copy; 0 / -1 */
int      rb_finished(const rbuf_t *r);                 /* 0 iff no error and all consumed */

/* ---------- a framed, buffered connection (for non-blocking event loops) ---------- */
typedef struct {
    int fd;
    uint8_t *rx; size_t rx_len, rx_cap, rx_consumed;
    uint8_t *tx; size_t tx_len, tx_off, tx_cap;
} conn_t;

int     conn_init(conn_t *c, int fd);       /* fd should already be non-blocking */
void    conn_close(conn_t *c);              /* close(fd) + free buffers; safe twice */

/* Read until EAGAIN. Returns bytes read (>0), 0 = peer closed (and nothing read),
 * -1 = error, -2 = nothing available right now (not an error). */
ssize_t conn_fill(conn_t *c);

/* 1 = a complete frame is returned (payload valid until the next conn_frame or
 * conn_fill on this conn), 0 = need more bytes, -1 = protocol error. */
int     conn_frame(conn_t *c, uint16_t *type, const uint8_t **payload, uint32_t *len);

int     conn_send(conn_t *c, uint16_t type, const void *payload, uint32_t len); /* queue; 0/-1 */
int     conn_flush(conn_t *c);              /* write until EAGAIN; 0 ok (maybe partial), -1 error */
size_t  conn_pending(const conn_t *c);      /* bytes still queued for sending */

/* ---------- blocking helpers (tools, tests, simple blocking fds) ---------- */
int frame_write_all(int fd, uint16_t type, const void *payload, uint32_t len);   /* 0 / -1 */
/* 1 = frame read (caller frees *payload_malloc), 0 = clean EOF before a frame, -1 = error */
int frame_read_blocking(int fd, uint16_t *type, uint8_t **payload_malloc, uint32_t *len);

#endif

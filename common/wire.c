#include "wire.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "protocol.h"
#include "util.h"

/* ======================= write buffer ======================= */

void wb_init(wbuf_t *w) { memset(w, 0, sizeof *w); }

void wb_free(wbuf_t *w)
{
    free(w->buf);
    memset(w, 0, sizeof *w);
}

void wb_reset(wbuf_t *w) { w->len = 0; w->err = 0; }

static void wb_reserve(wbuf_t *w, size_t extra)
{
    if (w->len + extra <= w->cap)
        return;
    size_t cap = w->cap ? w->cap : 256;
    while (cap < w->len + extra)
        cap *= 2;
    w->buf = xrealloc(w->buf, cap);
    w->cap = cap;
}

static void wb_put(wbuf_t *w, const void *p, size_t n)
{
    wb_reserve(w, n);
    if (n)
        memcpy(w->buf + w->len, p, n);
    w->len += n;
}

/* Big-endian ("network order") written with explicit shifts: portable, no htonl/htobe64. */
void wb_u8(wbuf_t *w, uint8_t v) { wb_put(w, &v, 1); }

void wb_u16(wbuf_t *w, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    wb_put(w, b, 2);
}

void wb_u32(wbuf_t *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    wb_put(w, b, 4);
}

void wb_u64(wbuf_t *w, uint64_t v)
{
    wb_u32(w, (uint32_t)(v >> 32));
    wb_u32(w, (uint32_t)v);
}

void wb_i32(wbuf_t *w, int32_t v) { wb_u32(w, (uint32_t)v); }
void wb_i64(wbuf_t *w, int64_t v) { wb_u64(w, (uint64_t)v); }

void wb_str(wbuf_t *w, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (n > 0xFFFF) {
        w->err = 1;
        return;
    }
    wb_u16(w, (uint16_t)n);
    wb_put(w, s, n);
}

void wb_blob(wbuf_t *w, const void *p, uint32_t n)
{
    wb_u32(w, n);
    wb_put(w, p, n);
}

/* ======================= read buffer ======================= */

void rb_init(rbuf_t *r, const uint8_t *p, size_t len)
{
    r->p = p;
    r->len = len;
    r->off = 0;
    r->err = 0;
}

/* Returns a pointer to n readable bytes and advances, or NULL (and sets err). */
static const uint8_t *rb_take(rbuf_t *r, size_t n)
{
    if (r->err || r->len - r->off < n) {
        r->err = 1;
        return NULL;
    }
    const uint8_t *q = r->p + r->off;
    r->off += n;
    return q;
}

uint8_t rb_u8(rbuf_t *r)
{
    const uint8_t *q = rb_take(r, 1);
    return q ? q[0] : 0;
}

uint16_t rb_u16(rbuf_t *r)
{
    const uint8_t *q = rb_take(r, 2);
    return q ? (uint16_t)((q[0] << 8) | q[1]) : 0;
}

uint32_t rb_u32(rbuf_t *r)
{
    const uint8_t *q = rb_take(r, 4);
    if (!q)
        return 0;
    return ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
}

uint64_t rb_u64(rbuf_t *r)
{
    uint64_t hi = rb_u32(r);
    uint64_t lo = rb_u32(r);
    return (hi << 32) | lo;
}

int32_t rb_i32(rbuf_t *r) { return (int32_t)rb_u32(r); }
int64_t rb_i64(rbuf_t *r) { return (int64_t)rb_u64(r); }

int rb_str(rbuf_t *r, char *out, size_t outsz)
{
    uint16_t n = rb_u16(r);
    if (r->err)
        return -1;
    if ((size_t)n >= outsz) {           /* no room for the NUL terminator */
        r->err = 1;
        return -1;
    }
    const uint8_t *q = rb_take(r, n);
    if (!q)
        return -1;
    memcpy(out, q, n);
    out[n] = '\0';
    return 0;
}

int rb_blob(rbuf_t *r, const uint8_t **p, uint32_t *n)
{
    uint32_t len = rb_u32(r);
    if (r->err)
        return -1;
    const uint8_t *q = rb_take(r, len);
    if (!q)
        return -1;
    *p = q;        /* zero-copy: points into the frame payload */
    *n = len;
    return 0;
}

int rb_finished(const rbuf_t *r)
{
    return (r->err == 0 && r->off == r->len) ? 0 : -1;
}

/* ======================= framed connection ======================= */

#define RX_MIN_FREE  65536
#define RX_MAX       (MAX_FRAME_BYTES + FRAME_HDR_BYTES + 65536)

int conn_init(conn_t *c, int fd)
{
    memset(c, 0, sizeof *c);
    c->fd = fd;
    return 0;
}

void conn_close(conn_t *c)
{
    if (c->fd >= 0)
        close(c->fd);
    free(c->rx);
    free(c->tx);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

/* Drop bytes of frames already handed out, so rx starts at the next unread byte.
 * Done lazily (at the next fill/frame call) so the last returned payload stays valid. */
static void rx_compact(conn_t *c)
{
    if (c->rx_consumed == 0)
        return;
    memmove(c->rx, c->rx + c->rx_consumed, c->rx_len - c->rx_consumed);
    c->rx_len -= c->rx_consumed;
    c->rx_consumed = 0;
}

ssize_t conn_fill(conn_t *c)
{
    rx_compact(c);
    ssize_t total = 0;
    for (;;) {
        if (c->rx_cap - c->rx_len < RX_MIN_FREE) {
            if (c->rx_cap >= RX_MAX)
                break;   /* a full max-size frame is already buffered; let the caller consume it */
            size_t cap = c->rx_cap ? c->rx_cap * 2 : 2 * RX_MIN_FREE;
            if (cap > RX_MAX)
                cap = RX_MAX;
            c->rx = xrealloc(c->rx, cap);
            c->rx_cap = cap;
        }
        ssize_t n = read(c->fd, c->rx + c->rx_len, c->rx_cap - c->rx_len);
        if (n > 0) {
            c->rx_len += (size_t)n;
            total += n;
            continue;
        }
        if (n == 0)                     /* peer closed: report data first, EOF next call */
            return total > 0 ? total : 0;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return total > 0 ? total : -2;
        return total > 0 ? total : -1;
    }
    return total > 0 ? total : -2;
}

int conn_frame(conn_t *c, uint16_t *type, const uint8_t **payload, uint32_t *len)
{
    rx_compact(c);
    if (c->rx_len < FRAME_HDR_BYTES)
        return 0;
    rbuf_t r;
    rb_init(&r, c->rx, FRAME_HDR_BYTES);
    uint32_t plen = rb_u32(&r);
    uint16_t t = rb_u16(&r);
    uint16_t ver = rb_u16(&r);
    if (ver != PROTO_VERSION || plen > MAX_FRAME_BYTES)
        return -1;
    if (c->rx_len < FRAME_HDR_BYTES + (size_t)plen)
        return 0;                       /* the rest of this frame hasn't arrived yet */
    *type = t;
    *payload = c->rx + FRAME_HDR_BYTES;
    *len = plen;
    c->rx_consumed = FRAME_HDR_BYTES + (size_t)plen;
    return 1;
}

static void put_header(uint8_t h[FRAME_HDR_BYTES], uint16_t type, uint32_t len)
{
    h[0] = (uint8_t)(len >> 24); h[1] = (uint8_t)(len >> 16);
    h[2] = (uint8_t)(len >> 8);  h[3] = (uint8_t)len;
    h[4] = (uint8_t)(type >> 8); h[5] = (uint8_t)type;
    h[6] = (uint8_t)(PROTO_VERSION >> 8); h[7] = (uint8_t)PROTO_VERSION;
}

int conn_send(conn_t *c, uint16_t type, const void *payload, uint32_t len)
{
    if (len > MAX_FRAME_BYTES)
        return -1;
    /* Reclaim the already-sent prefix before growing. */
    if (c->tx_off > 0 && c->tx_off == c->tx_len) {
        c->tx_off = c->tx_len = 0;
    } else if (c->tx_off > 65536 && c->tx_off * 2 > c->tx_len) {
        memmove(c->tx, c->tx + c->tx_off, c->tx_len - c->tx_off);
        c->tx_len -= c->tx_off;
        c->tx_off = 0;
    }
    size_t need = c->tx_len + FRAME_HDR_BYTES + len;
    if (need > c->tx_cap) {
        size_t cap = c->tx_cap ? c->tx_cap : 4096;
        while (cap < need)
            cap *= 2;
        c->tx = xrealloc(c->tx, cap);
        c->tx_cap = cap;
    }
    put_header(c->tx + c->tx_len, type, len);
    c->tx_len += FRAME_HDR_BYTES;
    if (len)
        memcpy(c->tx + c->tx_len, payload, len);
    c->tx_len += len;
    return 0;
}

int conn_flush(conn_t *c)
{
    while (c->tx_off < c->tx_len) {
        ssize_t n = write(c->fd, c->tx + c->tx_off, c->tx_len - c->tx_off);
        if (n > 0) {
            c->tx_off += (size_t)n;     /* partial writes are normal on sockets */
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;                   /* kernel buffer full: wait for POLLOUT */
        return -1;                      /* EPIPE, ECONNRESET, ... */
    }
    c->tx_off = c->tx_len = 0;
    return 0;
}

size_t conn_pending(const conn_t *c)
{
    return c->tx_len - c->tx_off;
}

/* ======================= blocking helpers ======================= */

static int write_all(int fd, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n > 0) {
        ssize_t w = write(fd, b, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

/* 1 = got n bytes, 0 = EOF before any byte, -1 = error or EOF mid-way */
static int read_all(int fd, void *p, size_t n)
{
    uint8_t *b = p;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, b + got, n - got);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return got == 0 ? 0 : -1;
        got += (size_t)r;
    }
    return 1;
}

int frame_write_all(int fd, uint16_t type, const void *payload, uint32_t len)
{
    if (len > MAX_FRAME_BYTES)
        return -1;
    uint8_t h[FRAME_HDR_BYTES];
    put_header(h, type, len);
    if (write_all(fd, h, sizeof h) < 0)
        return -1;
    return len ? write_all(fd, payload, len) : 0;
}

int frame_read_blocking(int fd, uint16_t *type, uint8_t **payload_malloc, uint32_t *len)
{
    uint8_t h[FRAME_HDR_BYTES];
    int r = read_all(fd, h, sizeof h);
    if (r <= 0)
        return r;
    rbuf_t rb;
    rb_init(&rb, h, sizeof h);
    uint32_t plen = rb_u32(&rb);
    uint16_t t = rb_u16(&rb);
    uint16_t ver = rb_u16(&rb);
    if (ver != PROTO_VERSION || plen > MAX_FRAME_BYTES) {
        errno = EPROTO;
        return -1;
    }
    uint8_t *p = xmalloc(plen ? plen : 1);
    if (plen && read_all(fd, p, plen) != 1) {
        free(p);
        return -1;
    }
    *type = t;
    *payload_malloc = p;
    *len = plen;
    return 1;
}

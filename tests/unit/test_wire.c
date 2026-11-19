#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "check.h"
#include "net.h"
#include "protocol.h"
#include "wire.h"

static void test_buffers(void)
{
    wbuf_t w;
    wb_init(&w);
    wb_u8(&w, 0xAB);
    wb_u16(&w, 0xBEEF);
    wb_u32(&w, 0);
    wb_u32(&w, UINT32_MAX);
    wb_u64(&w, 0x0102030405060708ULL);
    wb_i32(&w, -42);
    wb_i64(&w, -1234567890123LL);
    wb_str(&w, "");
    wb_str(&w, "hello");
    wb_blob(&w, "\0\1\2", 3);
    CHECK_EQ_INT(w.err, 0);
    /* big-endian check on the u16 */
    CHECK_EQ_INT(w.buf[1], 0xBE);
    CHECK_EQ_INT(w.buf[2], 0xEF);

    rbuf_t r;
    rb_init(&r, w.buf, w.len);
    CHECK_EQ_INT(rb_u8(&r), 0xAB);
    CHECK_EQ_INT(rb_u16(&r), 0xBEEF);
    CHECK_EQ_INT(rb_u32(&r), 0);
    CHECK(rb_u32(&r) == UINT32_MAX);
    CHECK(rb_u64(&r) == 0x0102030405060708ULL);
    CHECK_EQ_INT(rb_i32(&r), -42);
    CHECK(rb_i64(&r) == -1234567890123LL);
    char s[16];
    CHECK_EQ_INT(rb_str(&r, s, sizeof s), 0);
    CHECK_EQ_STR(s, "");
    CHECK_EQ_INT(rb_str(&r, s, sizeof s), 0);
    CHECK_EQ_STR(s, "hello");
    const uint8_t *bp; uint32_t bn;
    CHECK_EQ_INT(rb_blob(&r, &bp, &bn), 0);
    CHECK_EQ_INT(bn, 3);
    CHECK(bp && bp[2] == 2);
    CHECK_EQ_INT(rb_finished(&r), 0);

    /* reading past the end sets err */
    CHECK_EQ_INT(rb_u32(&r), 0);
    CHECK(r.err != 0);
    CHECK_EQ_INT(rb_finished(&r), -1);

    /* a string longer than the destination fails */
    wb_reset(&w);
    wb_str(&w, "much too long for four bytes");
    rb_init(&r, w.buf, w.len);
    char tiny[4];
    CHECK_EQ_INT(rb_str(&r, tiny, sizeof tiny), -1);

    /* a 65536-byte string cannot be encoded */
    char *big = malloc(65537);
    memset(big, 'x', 65536);
    big[65536] = '\0';
    wb_reset(&w);
    wb_str(&w, big);
    CHECK(w.err != 0);
    free(big);

    /* leftover bytes => not finished */
    wb_reset(&w);
    wb_u32(&w, 7);
    wb_u8(&w, 1);
    rb_init(&r, w.buf, w.len);
    (void)rb_u32(&r);
    CHECK_EQ_INT(rb_finished(&r), -1);

    wb_free(&w);
}

static void test_conn_framing(void)
{
    int sv[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    set_nonblock(sv[0]);
    set_nonblock(sv[1]);

    conn_t a, b;
    conn_init(&a, sv[0]);
    conn_init(&b, sv[1]);

    /* three frames, the middle one empty */
    CHECK_EQ_INT(conn_send(&a, 0x0101, "abc", 3), 0);
    CHECK_EQ_INT(conn_send(&a, 0x0109, NULL, 0), 0);
    char big[5000];
    memset(big, 'z', sizeof big);
    CHECK_EQ_INT(conn_send(&a, 0x0105, big, sizeof big), 0);
    CHECK_EQ_INT((int)conn_pending(&a), 3 * FRAME_HDR_BYTES + 3 + 5000);
    CHECK_EQ_INT(conn_flush(&a), 0);
    CHECK_EQ_INT((int)conn_pending(&a), 0);

    /* receive all at once */
    CHECK(conn_fill(&b) > 0);
    uint16_t t; const uint8_t *p; uint32_t n;
    CHECK_EQ_INT(conn_frame(&b, &t, &p, &n), 1);
    CHECK_EQ_INT(t, 0x0101);
    CHECK_EQ_INT(n, 3);
    CHECK(memcmp(p, "abc", 3) == 0);
    CHECK_EQ_INT(conn_frame(&b, &t, &p, &n), 1);
    CHECK_EQ_INT(t, 0x0109);
    CHECK_EQ_INT(n, 0);
    CHECK_EQ_INT(conn_frame(&b, &t, &p, &n), 1);
    CHECK_EQ_INT(t, 0x0105);
    CHECK_EQ_INT(n, 5000);
    CHECK(p[4999] == 'z');
    CHECK_EQ_INT(conn_frame(&b, &t, &p, &n), 0);
    /* nothing more to read right now */
    CHECK_EQ_INT((int)conn_fill(&b), -2);

    /* receive one byte at a time: frame appears only when complete */
    CHECK_EQ_INT(conn_send(&a, 0x0102, "hello", 5), 0);
    CHECK_EQ_INT(conn_flush(&a), 0);
    uint8_t raw[FRAME_HDR_BYTES + 5];
    ssize_t got = read(sv[1], raw, sizeof raw);
    CHECK_EQ_INT((int)got, (int)sizeof raw);
    int sv2[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv2), 0);
    set_nonblock(sv2[1]);
    conn_t c;
    conn_init(&c, sv2[1]);
    int frames = 0;
    for (size_t i = 0; i < sizeof raw; i++) {
        CHECK_EQ_INT((int)write(sv2[0], raw + i, 1), 1);
        conn_fill(&c);
        int r = conn_frame(&c, &t, &p, &n);
        if (i + 1 < sizeof raw)
            CHECK_EQ_INT(r, 0);
        else if (r == 1) {
            frames++;
            CHECK_EQ_INT(t, 0x0102);
            CHECK(n == 5 && memcmp(p, "hello", 5) == 0);
        }
    }
    CHECK_EQ_INT(frames, 1);

    /* bad version => protocol error */
    uint8_t bad[FRAME_HDR_BYTES] = { 0, 0, 0, 0, 0x01, 0x01, 0x00, 0x09 };
    CHECK_EQ_INT((int)write(sv2[0], bad, sizeof bad), (int)sizeof bad);
    conn_fill(&c);
    CHECK_EQ_INT(conn_frame(&c, &t, &p, &n), -1);

    /* peer closed => conn_fill returns 0 */
    close(sv2[0]);
    conn_t d;
    int sv3[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv3), 0);
    set_nonblock(sv3[1]);
    conn_init(&d, sv3[1]);
    close(sv3[0]);
    CHECK_EQ_INT((int)conn_fill(&d), 0);

    conn_close(&a);
    conn_close(&b);
    conn_close(&c);
    conn_close(&d);
}

static void test_blocking_helpers(void)
{
    int sv[2];
    CHECK_EQ_INT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    CHECK_EQ_INT(frame_write_all(sv[0], 0x0403, "evt", 3), 0);
    uint16_t t; uint8_t *p = NULL; uint32_t n = 0;
    CHECK_EQ_INT(frame_read_blocking(sv[1], &t, &p, &n), 1);
    CHECK_EQ_INT(t, 0x0403);
    CHECK(n == 3 && memcmp(p, "evt", 3) == 0);
    free(p);
    close(sv[0]);
    CHECK_EQ_INT(frame_read_blocking(sv[1], &t, &p, &n), 0);   /* clean EOF */
    close(sv[1]);
}

int main(void)
{
    test_buffers();
    test_conn_framing();
    test_blocking_helpers();
    return CHECK_SUMMARY();
}

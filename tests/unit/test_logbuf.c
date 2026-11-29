/* Unit test for the per-job output ring (src/scheduler/logbuf.c, A2).
 * Compares the ring against a simple model: "the last LOGBUF_BYTES bytes ever
 * appended", across small appends, wrap-around and one oversized append. */
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "logbuf.h"

#define CAP LOGBUF_BYTES

/* Reassemble the ring's two segments into out; returns the byte count. */
static size_t ring_bytes(uint32_t job, uint8_t *out)
{
    const uint8_t *p1, *p2;
    size_t n1, n2;
    logbuf_segments(job, &p1, &n1, &p2, &n2);
    if (n1) memcpy(out, p1, n1);
    if (n2) memcpy(out + n1, p2, n2);
    return n1 + n2;
}

/* model: everything appended so far for one job */
static uint8_t *g_model;
static size_t   g_model_len;

static void append_both(uint32_t job, const uint8_t *d, size_t n)
{
    logbuf_append(job, d, (uint32_t)n);
    g_model = realloc(g_model, g_model_len + n);
    memcpy(g_model + g_model_len, d, n);
    g_model_len += n;
}

static int ring_matches_model(uint32_t job)
{
    static uint8_t got[CAP];
    size_t n = ring_bytes(job, got);
    size_t want = g_model_len < CAP ? g_model_len : CAP;
    if (n != want || logbuf_size(job) != want)
        return 0;
    return memcmp(got, g_model + (g_model_len - want), want) == 0;
}

int main(void)
{
    /* unknown / out-of-range jobs */
    CHECK_EQ_INT(logbuf_size(7), 0);
    logbuf_append(0, (const uint8_t *)"x", 1);
    logbuf_append(MAX_JOBS + 1, (const uint8_t *)"x", 1);
    CHECK_EQ_INT(logbuf_size(0), 0);
    CHECK_EQ_INT(logbuf_size(MAX_JOBS + 1), 0);
    const uint8_t *p1, *p2; size_t n1, n2;
    logbuf_segments(7, &p1, &n1, &p2, &n2);
    CHECK(p1 == NULL && n1 == 0 && p2 == NULL && n2 == 0);

    /* small appends, no wrap: one segment */
    append_both(1, (const uint8_t *)"hello ", 6);
    append_both(1, (const uint8_t *)"world\n", 6);
    CHECK(ring_matches_model(1));
    logbuf_segments(1, &p1, &n1, &p2, &n2);
    CHECK_EQ_INT(n1, 12);
    CHECK_EQ_INT(n2, 0);

    /* fill past the end: wrap-around, two segments, oldest bytes dropped */
    uint8_t *big = malloc(3 * CAP);
    for (size_t i = 0; i < 3 * CAP; i++)
        big[i] = (uint8_t)(i * 7 + i / 251);
    append_both(1, big, 60000);
    CHECK(ring_matches_model(1));
    append_both(1, big + 60000, 10000);          /* now 70012 bytes total > CAP */
    CHECK(ring_matches_model(1));
    logbuf_segments(1, &p1, &n1, &p2, &n2);
    CHECK(n2 > 0);                                /* content wraps */
    CHECK_EQ_INT(n1 + n2, CAP);

    /* many odd-sized appends keep matching the model */
    size_t off = 0;
    for (int k = 0; k < 200; k++) {
        size_t n = (size_t)(k * 977 % 5003) + 1;
        if (off + n > 3 * CAP) off = 0;
        append_both(1, big + off, n);
        off += n;
        if (!ring_matches_model(1)) { CHECK(0); break; }
    }
    CHECK(ring_matches_model(1));

    /* one append larger than the ring keeps exactly its last CAP bytes */
    append_both(1, big, 2 * CAP + 123);
    CHECK(ring_matches_model(1));
    logbuf_segments(1, &p1, &n1, &p2, &n2);
    CHECK_EQ_INT(n1, CAP);
    CHECK_EQ_INT(n2, 0);

    /* exactly CAP bytes into a fresh ring */
    logbuf_append(2, big, CAP);
    static uint8_t got[CAP];
    CHECK_EQ_INT(ring_bytes(2, got), CAP);
    CHECK(memcmp(got, big, CAP) == 0);

    /* rings are independent */
    CHECK(ring_matches_model(1));

    free(big);
    free(g_model);
    return CHECK_SUMMARY();
}

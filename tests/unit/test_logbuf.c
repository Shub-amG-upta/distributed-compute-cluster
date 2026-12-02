/* Unit test for src/scheduler/logbuf.c (A2 ring, A5 follows).
 * Part 1 compares the ring against a simple model: "the last LOGBUF_BYTES bytes
 * ever appended". Part 2 checks follow subscriptions, footers, backpressure and
 * the run-boundary marker, with server_send/server_pending faked below. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "logbuf.h"
#include "msg.h"
#include "protocol.h"
#include "server.h"

/* ---- fake server: records what logbuf.c sends ---- */
typedef struct { int conn; uint16_t type; uint32_t job; char text[512]; size_t n; } sent_t;
static sent_t g_sent[256];
static int    g_nsent;
static size_t g_pending[8];           /* fake tx backlog per conn id (0..7) */

int server_send(int conn_id, uint16_t type, const void *msg)
{
    sent_t *s = &g_sent[g_nsent < 255 ? g_nsent++ : 255];
    memset(s, 0, sizeof *s);
    s->conn = conn_id;
    s->type = type;
    if (type == MSG_S_LOG_DATA) {
        const m_log_data_t *d = msg;
        s->job = d->job_id;
        s->n = d->len;
        memcpy(s->text, d->data, d->len < sizeof s->text - 1 ? d->len : sizeof s->text - 1);
    } else if (type == MSG_S_LOG_END) {
        const m_log_end_t *e = msg;
        s->job = e->job_id;
        snprintf(s->text, sizeof s->text, "%s", e->footer);
    }
    return 0;
}
size_t server_pending(int conn_id) { return conn_id >= 0 && conn_id < 8 ? g_pending[conn_id] : 0; }
/* logbuf.c's out_job_state_changed also calls deps.c (A7): not under test here */
void deps_on_job_state(const job_t *job, job_state_t from, job_state_t to) { (void)job; (void)from; (void)to; }

static int count_to(int conn, uint16_t type)
{
    int n = 0;
    for (int i = 0; i < g_nsent; i++)
        if (g_sent[i].conn == conn && g_sent[i].type == type)
            n++;
    return n;
}
static const sent_t *last_to(int conn)
{
    for (int i = g_nsent - 1; i >= 0; i--)
        if (g_sent[i].conn == conn)
            return &g_sent[i];
    return NULL;
}
static void sent_reset(void) { g_nsent = 0; memset(g_pending, 0, sizeof g_pending); }

static void test_follows(void)
{
    const uint8_t *msg = (const uint8_t *)"tick 1\n";
    job_t j;
    memset(&j, 0, sizeof j);
    j.id = 50;
    j.worker_id = 1001;

    /* two followers both get each append, as S_LOG_DATA with the same bytes */
    sent_reset();
    logbuf_subscribe(1, 50);
    logbuf_subscribe(2, 50);
    logbuf_subscribe(2, 50);                       /* duplicate: ignored */
    CHECK_EQ_INT(logbuf_follower_count(50), 2);
    logbuf_append(50, msg, 7);
    CHECK_EQ_INT(count_to(1, MSG_S_LOG_DATA), 1);
    CHECK_EQ_INT(count_to(2, MSG_S_LOG_DATA), 1);
    CHECK_EQ_STR(last_to(2)->text, "tick 1\n");
    logbuf_append(51, msg, 7);                     /* other job: not forwarded */
    CHECK_EQ_INT(g_nsent, 2);

    /* C_LOGS_STOP: empty footer to that follower only, then nothing more */
    logbuf_unsubscribe(1, 50, "");
    CHECK_EQ_INT(last_to(1)->type, MSG_S_LOG_END);
    CHECK_EQ_STR(last_to(1)->text, "");
    logbuf_unsubscribe(1, 50, "");                 /* not subscribed: nothing sent */
    CHECK_EQ_INT(count_to(1, MSG_S_LOG_END), 1);
    logbuf_append(50, msg, 7);
    CHECK_EQ_INT(count_to(1, MSG_S_LOG_DATA), 1);
    CHECK_EQ_INT(count_to(2, MSG_S_LOG_DATA), 2);

    /* run boundary: RUNNING -> QUEUED appends the marker (to ring and follower) */
    logbuf_on_job_state(&j, JOB_QUEUED, JOB_RUNNING);   /* remembers Worker 1001 */
    j.worker_id = -1;                                   /* B may clear it first */
    logbuf_on_job_state(&j, JOB_RUNNING, JOB_QUEUED);
    CHECK(strstr(last_to(2)->text, "[osn] --- job left Worker 1001; output below is from the next run ---") != NULL);
    int before = count_to(2, MSG_S_LOG_DATA);
    logbuf_on_job_state(&j, JOB_LOST, JOB_QUEUED);      /* LOST -> QUEUED: no second marker */
    CHECK_EQ_INT(count_to(2, MSG_S_LOG_DATA), before);
    logbuf_on_job_state(&j, JOB_QUEUED, JOB_RUNNING);
    CHECK_EQ_INT(logbuf_follower_count(50), 1);         /* not terminal: still following */

    /* job becomes terminal: footer, follow removed */
    logbuf_on_job_state(&j, JOB_RUNNING, JOB_COMPLETED);
    CHECK_EQ_INT(last_to(2)->type, MSG_S_LOG_END);
    CHECK_EQ_STR(last_to(2)->text, "-- Job 50 finished --");
    CHECK_EQ_INT(logbuf_follower_count(50), 0);

    /* disconnect: subscriptions dropped silently */
    sent_reset();
    logbuf_subscribe(3, 60);
    logbuf_subscribe(3, 61);
    logbuf_subscribe(4, 60);
    logbuf_drop_conn(3);
    CHECK_EQ_INT(logbuf_follower_count(60), 1);
    CHECK_EQ_INT(logbuf_follower_count(61), 0);
    CHECK_EQ_INT(g_nsent, 0);

    /* backpressure: above 1 MiB pending, data is skipped; once below 256 KiB a
     * notice is sent first, then data flows again */
    g_pending[4] = 2u * 1024 * 1024;
    logbuf_append(60, msg, 7);
    logbuf_append(60, msg, 7);
    CHECK_EQ_INT(count_to(4, MSG_S_LOG_DATA), 0);
    g_pending[4] = 512u * 1024;                          /* draining, not low enough */
    logbuf_append(60, msg, 7);
    CHECK_EQ_INT(count_to(4, MSG_S_LOG_DATA), 0);
    g_pending[4] = 1000;
    logbuf_append(60, msg, 7);
    CHECK_EQ_INT(count_to(4, MSG_S_LOG_DATA), 2);        /* notice + data */
    CHECK(strstr(g_sent[g_nsent - 2].text, "some output was skipped") != NULL);
    CHECK_EQ_STR(g_sent[g_nsent - 1].text, "tick 1\n");
    logbuf_append(60, msg, 7);
    CHECK_EQ_INT(count_to(4, MSG_S_LOG_DATA), 3);        /* no second notice */
    CHECK_EQ_INT((int)logbuf_size(60), 5 * 7);           /* the ring kept everything */
    logbuf_drop_conn(4);
}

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

    test_follows();
    free(g_model);
    return CHECK_SUMMARY();
}

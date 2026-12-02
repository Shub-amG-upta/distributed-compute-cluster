/* Unit test for src/scheduler/transfer.c (A6): FIFO order, chunking, the
 * low-water flow control, missing files and cleanup. server_* is faked. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "msg.h"
#include "protocol.h"
#include "server.h"
#include "sha256.h"
#include "transfer.h"

/* ---- fake server: one connection (id 7) for worker 1001 ---- */
static bool     g_connected = true;
static size_t   g_pending;                 /* grows as frames are queued; "flushed" by tests */
static uint16_t g_types[4096];
static int      g_nframes;
static uint8_t *g_file_rx;                 /* reassembled S_BIN_CHUNK data */
static size_t   g_file_rx_len;
static m_bin_begin_t g_begin;

int server_worker_conn(int32_t wid) { return (g_connected && wid == 1001) ? 7 : -1; }
size_t server_pending(int conn_id) { return conn_id == 7 ? g_pending : 0; }
int server_send_frame(int conn_id, uint16_t type, const void *payload, uint32_t len)
{
    CHECK_EQ_INT(conn_id, 7);
    if (g_nframes < 4096)
        g_types[g_nframes++] = type;
    g_pending += len + FRAME_HDR_BYTES;
    if (type == MSG_S_BIN_CHUNK) {
        m_bin_chunk_t c;
        CHECK_EQ_INT(msg_decode(type, payload, len, &c), 0);
        g_file_rx = realloc(g_file_rx, g_file_rx_len + c.len);
        memcpy(g_file_rx + g_file_rx_len, c.data, c.len);
        g_file_rx_len += c.len;
    } else if (type == MSG_S_BIN_BEGIN) {
        CHECK_EQ_INT(msg_decode(type, payload, len, &g_begin), 0);
    }
    return 0;
}

static void reset(void) { g_nframes = 0; g_pending = 0; free(g_file_rx); g_file_rx = NULL; g_file_rx_len = 0; }

static int count(uint16_t type)
{
    int n = 0;
    for (int i = 0; i < g_nframes; i++)
        n += g_types[i] == type;
    return n;
}

static int lowest_free_fd(void)
{
    int fd = open("/dev/null", O_RDONLY);
    close(fd);
    return fd;
}

int main(void)
{
    /* a 1 MB test file with known content and hash */
    char path[] = "/tmp/osn_xfer_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    size_t size = 1024 * 1024 + 123;        /* 16 full chunks + a partial one */
    uint8_t *data = malloc(size);
    for (size_t i = 0; i < size; i++)
        data[i] = (uint8_t)(i * 31 + i / 977);
    CHECK_EQ_INT(write(fd, data, size), (long)size);
    close(fd);
    char hash[HASH_HEX_LEN + 1];
    uint64_t sz;
    CHECK_EQ_INT(sha256_file(path, hash, &sz), 0);
    CHECK_EQ_INT((long)sz, (long)size);

    /* ---- order: CKPT_PUT, BIN_BEGIN, BIN_CHUNK..., BIN_END, START_JOB, KILL_JOB ---- */
    reset();
    int free_fd = lowest_free_fd();
    uint8_t ck[] = "state 41\n";
    m_ckpt_put_t cp = { .job_id = 5, .seq = 3, .data = ck, .len = sizeof ck - 1 };
    m_start_job_t st;
    memset(&st, 0, sizeof st);
    st.job_id = 5;
    m_kill_job_t kj = { .job_id = 5, .reason = KILL_CANCEL };
    xfer_enqueue_msg(1001, MSG_S_CKPT_PUT, &cp);
    xfer_enqueue_file(1001, 5, path, "/shown/path", hash, "prog", size);
    xfer_enqueue_msg(1001, MSG_S_START_JOB, &st);
    xfer_enqueue_msg(1001, MSG_S_KILL_JOB, &kj);   /* a kill never overtakes the start */
    CHECK(xfer_pending(1001));

    /* first pump: stops once ~256 KB is waiting in the connection (flow control) */
    xfer_pump(1001);
    CHECK(g_pending >= XFER_LOW_WATER);
    CHECK(g_pending < XFER_LOW_WATER + BIN_CHUNK_BYTES + 1024);
    CHECK_EQ_INT(g_types[0], MSG_S_CKPT_PUT);
    CHECK_EQ_INT(g_types[1], MSG_S_BIN_BEGIN);
    CHECK_EQ_INT(count(MSG_S_BIN_CHUNK), 4);
    CHECK_EQ_INT(count(MSG_S_START_JOB), 0);
    CHECK(lowest_free_fd() != free_fd);           /* the file is open now */

    /* the worker drains; we keep pumping until the queue is empty */
    int rounds = 1;
    while (xfer_pending(1001) && rounds < 100) {
        g_pending = 0;                            /* "conn_flush wrote everything" */
        xfer_pump(1001);
        rounds++;
    }
    CHECK(rounds >= 5);                           /* 1 MB at <= 256 KB per round */
    CHECK(!xfer_pending(1001));
    CHECK_EQ_INT(count(MSG_S_BIN_CHUNK), 17);
    CHECK_EQ_INT(g_types[g_nframes - 3], MSG_S_BIN_END);
    CHECK_EQ_INT(g_types[g_nframes - 2], MSG_S_START_JOB);
    CHECK_EQ_INT(g_types[g_nframes - 1], MSG_S_KILL_JOB);
    CHECK_EQ_INT((long)g_file_rx_len, (long)size);
    CHECK(g_file_rx && memcmp(g_file_rx, data, size) == 0);
    CHECK_EQ_STR(g_begin.hash, hash);
    CHECK_EQ_STR(g_begin.name, "prog");
    CHECK_EQ_INT((long)g_begin.size, (long)size);
    CHECK_EQ_INT(lowest_free_fd(), free_fd);      /* file closed when done */

    /* ---- a changed file is still sent (the worker rejects it), then START ---- */
    reset();
    char wrong[HASH_HEX_LEN + 1];
    memset(wrong, 'a', HASH_HEX_LEN);
    wrong[HASH_HEX_LEN] = '\0';
    xfer_enqueue_file(1001, 6, path, path, wrong, "prog", size);
    xfer_enqueue_msg(1001, MSG_S_START_JOB, &st);
    while (xfer_pending(1001)) { g_pending = 0; xfer_pump(1001); }
    CHECK_EQ_INT(count(MSG_S_BIN_BEGIN), 1);
    CHECK_EQ_INT(count(MSG_S_BIN_END), 1);
    CHECK_EQ_INT(g_types[g_nframes - 1], MSG_S_START_JOB);

    /* ---- missing file: nothing about it is sent, START still goes ---- */
    reset();
    xfer_enqueue_file(1001, 7, "/no/such/osn_file", "/no/such/osn_file", hash, "x", 10);
    xfer_enqueue_msg(1001, MSG_S_START_JOB, &st);
    xfer_pump(1001);
    CHECK_EQ_INT(g_nframes, 1);
    CHECK_EQ_INT(g_types[0], MSG_S_START_JOB);

    /* ---- worker disconnects mid-transfer: queue freed, file closed ---- */
    reset();
    xfer_enqueue_file(1001, 8, path, path, hash, "prog", size);
    xfer_enqueue_msg(1001, MSG_S_START_JOB, &st);
    xfer_pump(1001);
    CHECK(xfer_pending(1001));
    CHECK(lowest_free_fd() != free_fd);
    xfer_drop_worker(1001);
    CHECK(!xfer_pending(1001));
    CHECK_EQ_INT(lowest_free_fd(), free_fd);

    /* ---- no connection: pumping drops the queue ---- */
    reset();
    xfer_enqueue_msg(1001, MSG_S_START_JOB, &st);
    g_connected = false;
    xfer_pump(1001);
    CHECK(!xfer_pending(1001));
    CHECK_EQ_INT(g_nframes, 0);
    g_connected = true;

    /* ---- unknown worker ids are ignored ---- */
    xfer_enqueue_msg(5, MSG_S_START_JOB, &st);
    CHECK(!xfer_pending(5));

    unlink(path);
    free(data);
    reset();
    return CHECK_SUMMARY();
}

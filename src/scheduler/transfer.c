/*
 * transfer.c — binaries and checkpoints to workers (Track A, A6).
 *
 * ORDER. The spec (Order of Scheduling Decisions, "after a worker is chosen")
 * requires checkpoint -> binary -> START_JOB. One TCP connection keeps bytes in
 * order, but a binary is streamed over many loop iterations, so any message
 * written straight to the connection could overtake it. Therefore EVERYTHING
 * for a worker goes through one FIFO queue per worker, kills included.
 *
 * FLOW CONTROL. A 30 MB binary is never read into memory and pushed into the
 * socket buffer in one go. xfer_pump() reads one 64 KB chunk at a time, and only
 * while the connection has less than XFER_LOW_WATER (256 KB) waiting to be
 * sent. The sender therefore goes no faster than the worker drains, scheduler
 * memory per transfer stays around 300 KB, and each loop iteration moves only a
 * few chunks, so `status`/`nodes` are still answered promptly.
 *
 * WHY NOT sendfile(). It avoids copying through user space, but its signature
 * differs between Linux and macOS, and we must re-hash the bytes anyway (to log
 * whether the file changed since submit). A read()/write() loop is portable.
 */
#include "transfer.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "msg.h"
#include "protocol.h"
#include "server.h"
#include "sha256.h"
#include "types.h"
#include "util.h"
#include "wire.h"

typedef enum { ITEM_MSG, ITEM_FILE } item_kind_t;

typedef struct item {
    struct item *next;
    item_kind_t  kind;
    /* ITEM_MSG: an already-encoded payload */
    uint16_t     type;
    uint8_t     *bytes;
    uint32_t     len;
    /* ITEM_FILE */
    uint32_t     job_id;
    char         path[OSN_PATH_MAX];
    char         display[OSN_PATH_MAX];
    char         hash[HASH_HEX_LEN + 1];
    char         name[256];
    uint64_t     size;
    int          fd;          /* opened lazily, on the first pump step */
    bool         begun;       /* S_BIN_BEGIN sent */
    uint64_t     sent;        /* bytes sent in S_BIN_CHUNKs */
    sha256_ctx   sha;         /* re-hash while sending */
} item_t;

typedef struct {
    item_t *head, *tail;
} queue_t;

/* Worker ids are FIRST_WORKER_ID .. FIRST_WORKER_ID + MAX_WORKERS - 1 and never reused. */
static queue_t g_q[MAX_WORKERS];

static queue_t *queue_of(int32_t wid)
{
    int i = wid - FIRST_WORKER_ID;
    return (i >= 0 && i < MAX_WORKERS) ? &g_q[i] : NULL;
}

static void push(queue_t *q, item_t *it)
{
    it->next = NULL;
    if (q->tail)
        q->tail->next = it;
    else
        q->head = it;
    q->tail = it;
}

static void free_item(item_t *it)
{
    if (it->kind == ITEM_FILE && it->fd >= 0)
        close(it->fd);
    free(it->bytes);
    free(it);
}

static void pop(queue_t *q)
{
    item_t *it = q->head;
    q->head = it->next;
    if (!q->head)
        q->tail = NULL;
    free_item(it);
}

/* ------------------------------------------------------------- enqueue */

void xfer_enqueue_msg(int32_t wid, uint16_t type, const void *msg)
{
    queue_t *q = queue_of(wid);
    if (!q)
        return;
    wbuf_t w;
    wb_init(&w);
    if (msg_encode(type, msg, &w) < 0) {
        log_line("Could not encode %s for Worker %d", msg_type_name(type), (int)wid);
        wb_free(&w);
        return;
    }
    item_t *it = xcalloc(1, sizeof *it);
    it->kind = ITEM_MSG;
    it->type = type;
    it->len = (uint32_t)w.len;
    it->bytes = xmalloc(w.len ? w.len : 1);
    memcpy(it->bytes, w.buf, w.len);     /* our own copy: the caller's pointers may die */
    it->fd = -1;
    wb_free(&w);
    push(q, it);
}

void xfer_enqueue_file(int32_t wid, uint32_t job_id, const char *path, const char *display_path,
                       const char *hash, const char *name, uint64_t size)
{
    queue_t *q = queue_of(wid);
    if (!q)
        return;
    item_t *it = xcalloc(1, sizeof *it);
    it->kind = ITEM_FILE;
    it->job_id = job_id;
    strlcpy_osn(it->path, path, sizeof it->path);
    strlcpy_osn(it->display, display_path, sizeof it->display);
    strlcpy_osn(it->hash, hash, sizeof it->hash);
    strlcpy_osn(it->name, name, sizeof it->name);
    it->size = size;
    it->fd = -1;
    push(q, it);
}

/* ---------------------------------------------------------------- pump */

/* Encode into one reused buffer: a 30 MB transfer is ~460 chunks, and a fresh
 * 64 KB malloc/free for each would only churn the allocator. */
static int send_encoded(int cid, uint16_t type, const void *msg)
{
    static wbuf_t w;
    static bool ready;
    if (!ready) {
        wb_init(&w);
        ready = true;
    }
    wb_reset(&w);
    if (msg_encode(type, msg, &w) < 0) {
        wb_reset(&w);                     /* clears the error flag for next time */
        return -1;
    }
    return server_send_frame(cid, type, w.buf, (uint32_t)w.len);
}

static void send_bin_end(int cid, item_t *it)
{
    m_bin_end_t e;
    memset(&e, 0, sizeof e);
    strlcpy_osn(e.hash, it->hash, sizeof e.hash);
    send_encoded(cid, MSG_S_BIN_END, &e);
}

/* Read up to n bytes, retrying short reads, so chunks are full-sized until EOF. */
static ssize_t read_full(int fd, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            break;                        /* end of file */
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/*
 * One step of a file transfer: BEGIN, or one CHUNK, or END.
 * Returns true when the item is finished (the caller pops it).
 */
static bool file_step(int cid, int32_t wid, item_t *it)
{
    if (!it->begun) {
        it->fd = open(it->path, O_RDONLY | O_CLOEXEC);
        if (it->fd < 0) {
            /* Nothing is sent: the worker will answer START_JOB with a cache
             * miss, and Track B retries (and gives up after 3 misses). */
            log_line("Job %u: cannot open %s: %s; the worker will report a cache miss",
                     it->job_id, it->display, strerror(errno));
            return true;
        }
        m_bin_begin_t b;
        memset(&b, 0, sizeof b);
        strlcpy_osn(b.hash, it->hash, sizeof b.hash);
        strlcpy_osn(b.name, it->name, sizeof b.name);
        b.size = it->size;
        send_encoded(cid, MSG_S_BIN_BEGIN, &b);
        sha256_init(&it->sha);
        it->begun = true;
        return false;
    }

    static uint8_t buf[BIN_CHUNK_BYTES];  /* one thread: one buffer is enough */
    ssize_t n = read_full(it->fd, buf, sizeof buf);
    if (n < 0) {
        /* Send END early: the worker sees too few bytes / a wrong hash, rejects
         * the file, and reports a cache miss when START_JOB arrives. */
        log_line("Job %u: read error on %s: %s; transfer cut short", it->job_id, it->display,
                 strerror(errno));
        send_bin_end(cid, it);
        return true;
    }
    if (n > 0) {
        m_bin_chunk_t c;
        memset(&c, 0, sizeof c);
        strlcpy_osn(c.hash, it->hash, sizeof c.hash);
        c.data = buf;
        c.len = (uint32_t)n;
        send_encoded(cid, MSG_S_BIN_CHUNK, &c);
        sha256_update(&it->sha, buf, (size_t)n);
        it->sent += (uint64_t)n;
        return false;
    }

    /* EOF: compare what we just sent with what was hashed at submit time. */
    uint8_t digest[32];
    char hex[HASH_HEX_LEN + 1];
    sha256_final(&it->sha, digest);
    sha256_hex(digest, hex);
    if (strcmp(hex, it->hash) == 0 && it->sent == it->size)
        log_line("Job %u: sent %s (%llu bytes, sha256 %.8s...) -> Worker %d", it->job_id,
                 it->display, (unsigned long long)it->sent, it->hash, (int)wid);
    else
        log_line("Job %u: %s changed since submit (hash mismatch); the worker will reject it",
                 it->job_id, it->display);
    send_bin_end(cid, it);               /* the worker verifies the hash itself */
    return true;
}

void xfer_pump(int32_t wid)
{
    queue_t *q = queue_of(wid);
    if (!q || !q->head)
        return;
    int cid = server_worker_conn(wid);
    if (cid < 0) {
        xfer_drop_worker(wid);            /* nobody to send to any more */
        return;
    }
    /* Low-water mark: add more only while little is waiting in the connection's
     * output buffer. Each pass therefore adds at most ~256 KB + one chunk. */
    while (q->head && server_pending(cid) < XFER_LOW_WATER) {
        item_t *it = q->head;
        bool done;
        if (it->kind == ITEM_MSG) {
            server_send_frame(cid, it->type, it->bytes, it->len);
            done = true;
        } else {
            done = file_step(cid, wid, it);
        }
        if (done)
            pop(q);
    }
}

void xfer_pump_all(void)
{
    for (int i = 0; i < MAX_WORKERS; i++)
        if (g_q[i].head)
            xfer_pump(FIRST_WORKER_ID + i);
}

bool xfer_pending(int32_t wid)
{
    queue_t *q = queue_of(wid);
    return q && q->head;
}

void xfer_drop_worker(int32_t wid)
{
    queue_t *q = queue_of(wid);
    if (!q)
        return;
    while (q->head)
        pop(q);                           /* closes an open file; frees encoded messages */
}

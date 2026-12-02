/* Checkpoints, worker side (spec §14). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ckpt.h"
#include "log.h"
#include "types.h"
#include "util.h"

static ckpt_send_fn g_send;

void ckpt_init(ckpt_send_fn send)
{
    g_send = send;
}

/* ======================= pending (placed before start) ======================= */

#define MAX_PENDING 16

static struct {
    bool     used;
    uint32_t job_id, seq;
    uint8_t *data;
    uint32_t len;
    int64_t  received_ms;
} g_pend[MAX_PENDING];

static void pend_free(int i)
{
    free(g_pend[i].data);
    memset(&g_pend[i], 0, sizeof g_pend[i]);
}

void ckpt_on_put(const m_ckpt_put_t *m)
{
    if (m->len > CKPT_MAX_BYTES) {
        log_line("Job %u: checkpoint of %u bytes is over the %d byte limit; ignored",
                 m->job_id, m->len, CKPT_MAX_BYTES);
        return;
    }
    /* The matching S_START_JOB comes next on the same TCP stream (§7.6), so this
     * normally lives for microseconds. A newer one for the same job replaces it. */
    int slot = -1, oldest = 0;
    for (int i = 0; i < MAX_PENDING; i++) {
        if (g_pend[i].used && g_pend[i].job_id == m->job_id) {
            slot = i;
            break;
        }
        if (!g_pend[i].used && slot < 0)
            slot = i;
        if (g_pend[i].received_ms < g_pend[oldest].received_ms)
            oldest = i;
    }
    if (slot < 0)
        slot = oldest;                  /* table full (never in practice): drop the oldest */
    uint8_t *copy = malloc(m->len ? m->len : 1);
    if (copy == NULL)
        return;
    memcpy(copy, m->data, m->len);
    pend_free(slot);
    g_pend[slot].used = true;
    g_pend[slot].job_id = m->job_id;
    g_pend[slot].seq = m->seq;
    g_pend[slot].data = copy;
    g_pend[slot].len = m->len;
    g_pend[slot].received_ms = now_ms();
}

bool ckpt_take(uint32_t job_id, uint8_t **data, uint32_t *len)
{
    for (int i = 0; i < MAX_PENDING; i++) {
        if (g_pend[i].used && g_pend[i].job_id == job_id) {
            *data = g_pend[i].data;     /* ownership moves to the caller */
            *len = g_pend[i].len;
            g_pend[i].data = NULL;
            pend_free(i);
            return true;
        }
    }
    return false;
}

void ckpt_expire(int64_t now)
{
    for (int i = 0; i < MAX_PENDING; i++) {
        if (g_pend[i].used && now - g_pend[i].received_ms > CKPT_PENDING_TTL_MS) {
            log_line("Job %u: placed checkpoint dropped (no S_START_JOB within %d s)",
                     g_pend[i].job_id, CKPT_PENDING_TTL_MS / 1000);
            pend_free(i);
        }
    }
}

void ckpt_clear_pending(void)
{
    for (int i = 0; i < MAX_PENDING; i++)
        if (g_pend[i].used)
            pend_free(i);
}

/* ======================= polling a running job ======================= */

static int64_t mtime_ns(const struct stat *st)
{
#ifdef __APPLE__
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#endif
}

void ckpt_poll(wjob_t *w, bool final)
{
    (void)final;   /* the final look is the same check; it just runs once more, at the end */
    char path[128];
    snprintf(path, sizeof path, "%s/checkpoint/state", w->dir);

    /* Change detection without inotify: compare (inode, size, mtime in ns) with the
     * last version we handled. The job replaces the file with rename(), which
     * swaps in a NEW inode: so even two saves within one timestamp tick with the
     * same size (e.g. "5\n" then "5\n" again on SIGTERM) are seen as new. */
    struct stat st;
    if (stat(path, &st) < 0)
        return;                         /* no checkpoint written (yet) */
    if (w->ck_have && (uint64_t)st.st_ino == w->ck_ino && (uint64_t)st.st_size == w->ck_size &&
        mtime_ns(&st) == w->ck_mtime_ns)
        return;                         /* unchanged */

    if (st.st_size > CKPT_MAX_BYTES) {
        if (!w->ck_too_big)
            log_line("Job %u: checkpoint too large (%lld bytes, limit %d); not sent",
                     w->job_id, (long long)st.st_size, CKPT_MAX_BYTES);
        w->ck_too_big = true;
        w->ck_have = true;              /* remember it, so we don't re-read it every tick */
        w->ck_ino = (uint64_t)st.st_ino;
        w->ck_size = (uint64_t)st.st_size;
        w->ck_mtime_ns = mtime_ns(&st);
        return;
    }

    /* Reading needs no lock: the job only ever REPLACES the file with rename(),
     * so the inode we open is always one complete version, even if the job
     * renames a newer one over it while we read. */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    struct stat fst;                    /* the tuple of the version we actually read */
    uint8_t buf[CKPT_MAX_BYTES];
    ssize_t got = 0, r;
    if (fstat(fd, &fst) < 0 || fst.st_size > CKPT_MAX_BYTES) {
        close(fd);
        return;
    }
    while (got < (ssize_t)sizeof buf && (r = read(fd, buf + got, sizeof buf - (size_t)got)) != 0) {
        if (r < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return;
        }
        got += r;
    }
    close(fd);

    bool first = !w->ck_have;
    w->ck_have = true;
    w->ck_too_big = false;
    w->ck_ino = (uint64_t)fst.st_ino;
    w->ck_size = (uint64_t)fst.st_size;
    w->ck_mtime_ns = mtime_ns(&fst);

    /* The first version we see may be the one WE placed before exec (S_CKPT_PUT).
     * Don't echo that back to the scheduler, which sent it to us. */
    if (first && w->pending_ckpt != NULL && (uint32_t)got == w->pending_ckpt_len &&
        memcmp(buf, w->pending_ckpt, (size_t)got) == 0)
        return;

    m_checkpoint_t c = { .job_id = w->job_id, .data = buf, .len = (uint32_t)got };
    if (g_send != NULL)
        g_send(MSG_W_CHECKPOINT, &c);
}

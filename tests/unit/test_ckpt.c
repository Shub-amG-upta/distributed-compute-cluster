/* Unit tests for worker-side checkpoints (src/worker/ckpt.c): the pending table
 * (S_CKPT_PUT before S_START_JOB), expiry, and change detection in ckpt_poll. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "check.h"
#include "ckpt.h"
#include "sandbox.h"
#include "util.h"
#include "wjobs.h"

static int  g_sent;
static char g_last[128];

static int rec_send(uint16_t type, const void *msg)
{
    if (type == MSG_W_CHECKPOINT) {
        const m_checkpoint_t *c = msg;
        g_sent++;
        size_t n = c->len < sizeof g_last - 1 ? c->len : sizeof g_last - 1;
        memcpy(g_last, c->data, n);
        g_last[n] = '\0';
    }
    return 0;
}

/* Save like a job does: write state.tmp, rename() over state (new inode). */
static void save(const char *dir, const char *text, size_t len)
{
    char tmp[256], fin[256];
    snprintf(tmp, sizeof tmp, "%s/checkpoint/state.tmp", dir);
    snprintf(fin, sizeof fin, "%s/checkpoint/state", dir);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        if (write(fd, text, len) != (ssize_t)len)
            perror("write");
        close(fd);
    }
    rename(tmp, fin);
}
#define SAVE(dir, s) save((dir), (s), strlen(s))

static m_ckpt_put_t put(uint32_t job, uint32_t seq, const char *text)
{
    m_ckpt_put_t m = { .job_id = job, .seq = seq, .data = (const uint8_t *)text, .len = (uint32_t)strlen(text) };
    return m;
}

int main(void)
{
    ckpt_init(rec_send);
    uint8_t *data;
    uint32_t len;

    /* ---- pending table ---- */
    CHECK(!ckpt_take(1, &data, &len));
    m_ckpt_put_t m = put(1, 1, "5\n");
    ckpt_on_put(&m);
    m = put(1, 2, "6\n");                               /* newer one for the same job replaces it */
    ckpt_on_put(&m);
    m = put(2, 3, "9\n");
    ckpt_on_put(&m);
    CHECK(ckpt_take(1, &data, &len));
    CHECK_EQ_INT((int)len, 2);
    CHECK(memcmp(data, "6\n", 2) == 0);
    free(data);
    CHECK(!ckpt_take(1, &data, &len));                  /* taken = gone */

    static uint8_t big[CKPT_MAX_BYTES + 1];
    m_ckpt_put_t bm = { .job_id = 3, .seq = 4, .data = big, .len = sizeof big };
    ckpt_on_put(&bm);                                   /* over the limit: ignored */
    CHECK(!ckpt_take(3, &data, &len));

    ckpt_expire(now_ms() + 1000);                       /* young: kept */
    CHECK(ckpt_take(2, &data, &len));
    free(data);
    m = put(4, 5, "1\n");
    ckpt_on_put(&m);
    ckpt_expire(now_ms() + CKPT_PENDING_TTL_MS + 1000); /* no START within 30 s: dropped */
    CHECK(!ckpt_take(4, &data, &len));
    m = put(5, 6, "1\n");
    ckpt_on_put(&m);
    ckpt_clear_pending();                               /* connection lost */
    CHECK(!ckpt_take(5, &data, &len));

    /* ---- polling a job's checkpoint/state ---- */
    char root[64], ck[128];
    snprintf(root, sizeof root, "/tmp/osn_ckpttest_%d", (int)getpid());
    snprintf(ck, sizeof ck, "%s/checkpoint", root);
    rm_rf(root);
    CHECK(mkdir(root, 0755) == 0 && mkdir(ck, 0755) == 0);

    wjob_t *w = wjob_alloc(10);
    strcpy(w->dir, root);
    w->phase = WJ_RUNNING;

    g_sent = 0;
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 0);                            /* nothing saved yet */

    SAVE(root, "1\n");
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 1);
    CHECK_EQ_STR(g_last, "1\n");
    ckpt_poll(w, false);
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 1);                            /* unchanged: no duplicates */

    SAVE(root, "2\n");
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 2);
    CHECK_EQ_STR(g_last, "2\n");

    /* the SAME content saved again (ckpt_counter on SIGTERM): same size, maybe the
     * same mtime tick, but a new inode => it is a new version, and is sent */
    SAVE(root, "2\n");
    ckpt_poll(w, true);                                 /* final look before W_JOB_DONE */
    CHECK_EQ_INT(g_sent, 3);
    CHECK_EQ_STR(g_last, "2\n");

    /* too large: not sent, not re-read every tick; a smaller one later is sent */
    static char huge[CKPT_MAX_BYTES + 100];
    memset(huge, 'x', sizeof huge);
    save(root, huge, sizeof huge);
    ckpt_poll(w, false);
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 3);
    SAVE(root, "3\n");
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 4);
    CHECK_EQ_STR(g_last, "3\n");
    wjob_free(w);

    /* ---- a placed checkpoint is not echoed back ---- */
    w = wjob_alloc(11);
    strcpy(w->dir, root);
    w->phase = WJ_RUNNING;
    w->pending_ckpt = malloc(2);
    memcpy(w->pending_ckpt, "7\n", 2);
    w->pending_ckpt_len = 2;
    SAVE(root, "7\n");                                  /* what the sandbox placed before exec */
    g_sent = 0;
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 0);                            /* the scheduler's own data: no echo */
    SAVE(root, "8\n");                                  /* the job's first own save */
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 1);
    CHECK_EQ_STR(g_last, "8\n");
    wjob_free(w);                                       /* frees pending_ckpt */

    /* ---- a job that resumed and saved BEFORE our first look: sent ---- */
    w = wjob_alloc(12);
    strcpy(w->dir, root);
    w->pending_ckpt = malloc(2);
    memcpy(w->pending_ckpt, "7\n", 2);
    w->pending_ckpt_len = 2;
    SAVE(root, "8\n");
    g_sent = 0;
    ckpt_poll(w, false);
    CHECK_EQ_INT(g_sent, 1);
    wjob_free(w);

    CHECK_EQ_INT(rm_rf(root), 0);
    return CHECK_SUMMARY();
}

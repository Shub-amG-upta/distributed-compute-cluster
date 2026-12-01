/* Unit tests for the executable cache (src/worker/cache.c). No network: the cache
 * sends through a recorder installed with cache_init(). Run from the repo root
 * (uses tests/bin/pad_a, pad_b, pad_c, hello, built by `make progs`). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cache.h"
#include "check.h"
#include "sandbox.h"
#include "sha256.h"
#include "wjobs.h"

#define H1 "1111111111111111111111111111111111111111111111111111111111111111"
#define H2 "2222222222222222222222222222222222222222222222222222222222222222"
#define H3 "3333333333333333333333333333333333333333333333333333333333333333"
#define H4 "4444444444444444444444444444444444444444444444444444444444444444"
#define H5 "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789"

/* ---- recorders ---- */
static int  g_inv_count;                         /* W_CACHE_INV messages sent */
static int  g_last_inv_n;
static char g_last_inv[64][HASH_HEX_LEN + 1];
static int  g_stored_count;
static char g_last_stored[HASH_HEX_LEN + 1];

static int rec_send(uint16_t type, const void *msg)
{
    if (type == MSG_W_CACHE_INV) {
        const m_cache_inv_t *inv = msg;
        g_inv_count++;
        g_last_inv_n = inv->n;
        for (int i = 0; i < inv->n && i < 64; i++)
            strcpy(g_last_inv[i], inv->hash[i]);
    }
    return 0;
}
static void rec_stored(const char *hash)
{
    g_stored_count++;
    strcpy(g_last_stored, hash);
}
static int inv_has(const char *hash)
{
    for (int i = 0; i < g_last_inv_n; i++)
        if (strcmp(g_last_inv[i], hash) == 0)
            return 1;
    return 0;
}

static void touch(const char *dir, const char *name)
{
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd >= 0)
        close(fd);
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s (run from the repo root after `make progs`)\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*len);
    if (fread(b, 1, *len, f) != *len)
        exit(2);
    fclose(f);
    return b;
}

/* Send a file through BIN_BEGIN, BIN_CHUNKs, BIN_END like the scheduler (64 KiB chunks).
 * corrupt: flip one byte in the middle; size_delta: lie about the size. */
static void transfer(const char *path, const char *name, char hash_out[HASH_HEX_LEN + 1],
                     int corrupt, int size_delta)
{
    size_t len;
    uint8_t *data = slurp(path, &len);
    uint64_t sz;
    sha256_file(path, hash_out, &sz);
    m_bin_begin_t b;
    memset(&b, 0, sizeof b);
    strcpy(b.hash, hash_out);
    strcpy(b.name, name);
    b.size = (uint64_t)((int64_t)len + size_delta);
    cache_on_bin_begin(&b);
    if (corrupt)
        data[len / 2] ^= 0xff;
    for (size_t off = 0; off < len; off += BIN_CHUNK_BYTES) {
        m_bin_chunk_t c;
        memset(&c, 0, sizeof c);
        strcpy(c.hash, hash_out);
        c.data = data + off;
        c.len = (uint32_t)(len - off < BIN_CHUNK_BYTES ? len - off : BIN_CHUNK_BYTES);
        cache_on_bin_chunk(&c);
    }
    m_bin_end_t e;
    strcpy(e.hash, hash_out);
    cache_on_bin_end(&e);
    free(data);
}

static int count_files(const char *dir, const char *suffix)
{
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "ls -A '%s' | grep -c -- '%s' > /tmp/osn_cnt_%d", dir, suffix, (int)getpid());
    if (system(cmd) < 0)
        return -1;
    char p[64], buf[32] = "";
    snprintf(p, sizeof p, "/tmp/osn_cnt_%d", (int)getpid());
    FILE *f = fopen(p, "r");
    if (f) {
        if (!fgets(buf, sizeof buf, f))
            buf[0] = '\0';
        fclose(f);
    }
    unlink(p);
    return atoi(buf);
}

/* coarse filesystem timestamps (a few ms): space out operations so LRU order is real */
static void tick(void)
{
    usleep(30000);
}

int main(void)
{
    char root[128], dir[256], path[1024], p[2048];
    snprintf(root, sizeof root, "/tmp/osn_cachetest_%d", (int)getpid());
    snprintf(dir, sizeof dir, "%s/nested/cache", root);
    setenv("OSN_CACHE_DIR", dir, 1);
    unsetenv("OSN_CACHE_SIZE_MB");
    cache_init(rec_send, rec_stored);

    /* ================= C2: directory and lookup ================= */
    const char *d = cache_dir();
    CHECK(d != NULL);
    struct stat st;
    CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));       /* mkdir -p */
    CHECK(d != NULL && d[0] == '/');
    char real[1024];
    strcpy(real, d ? d : dir);                                /* /tmp -> /private/tmp on macOS */

    touch(real, "hello-" H1);
    touch(real, "." H2 ".part");                              /* temp file: never a hit */
    snprintf(p, sizeof p, "%s/dir-%s", real, H3);
    mkdir(p, 0755);                                           /* a directory is not a binary */
    snprintf(p, sizeof p, "%s/link-%s", real, H4);
    CHECK(symlink("/bin/sh", p) == 0);                        /* a symlink is not trusted */
    touch(real, "my_prog.v2-" H5);
    touch(real, "README");                                    /* not a cache file */

    CHECK_EQ_INT(cache_lookup(H1, path, sizeof path), 0);
    snprintf(p, sizeof p, "%s/hello-%s", real, H1);
    CHECK_EQ_STR(path, p);
    CHECK_EQ_INT(cache_lookup(H5, path, sizeof path), 0);
    CHECK_EQ_INT(cache_lookup(H2, path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup(H3, path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup(H4, path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup("", path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup("ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789", path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup("../../../../etc/passwd", path, sizeof path), -1);
    char tiny[16];
    CHECK_EQ_INT(cache_lookup(H1, tiny, sizeof tiny), -1);    /* never a truncated path */

    /* ================= C6: names ================= */
    char nm[128];
    cache_sanitize_name("my prog!.v2", nm, sizeof nm);
    CHECK_EQ_STR(nm, "my_prog_.v2");
    cache_sanitize_name("/home/u/bin/hello", nm, sizeof nm);
    CHECK_EQ_STR(nm, "hello");
    cache_sanitize_name(".hidden", nm, sizeof nm);
    CHECK_EQ_STR(nm, "_hidden");
    cache_sanitize_name("", nm, sizeof nm);
    CHECK_EQ_STR(nm, "bin");
    cache_sanitize_name("../../etc/x", nm, sizeof nm);
    CHECK_EQ_STR(nm, "x");

    /* ================= C6: inventory ================= */
    g_inv_count = 0;
    cache_send_inventory();
    CHECK_EQ_INT(g_inv_count, 1);
    CHECK_EQ_INT(g_last_inv_n, 2);                            /* H1, H5 — not dir/link/part/README */
    CHECK(inv_has(H1) && inv_has(H5));
    snprintf(p, sizeof p, "%s/.%s.part", real, H2);
    CHECK(access(p, F_OK) != 0);                              /* stale .part removed */
    snprintf(p, sizeof p, "%s/README", real);
    CHECK(access(p, F_OK) == 0);                              /* other files left alone */

    /* fresh directory for the transfer + LRU tests */
    rm_rf(root);
    d = cache_dir();
    strcpy(real, d ? d : dir);
    setenv("OSN_CACHE_SIZE_MB", "2", 1);
    CHECK(cache_limit_bytes() == 2u * 1024 * 1024);

    /* ================= C6: receive + verify ================= */
    char A[65], B[65], C[65], X[65];
    g_stored_count = 0;
    transfer("tests/bin/pad_a", "pad_a", A, 0, 0);
    CHECK_EQ_INT(g_stored_count, 1);
    CHECK_EQ_STR(g_last_stored, A);
    snprintf(p, sizeof p, "%s/pad_a-%s", real, A);
    struct stat orig;
    CHECK(stat("tests/bin/pad_a", &orig) == 0);
    CHECK(stat(p, &st) == 0 && st.st_size == orig.st_size && (st.st_mode & 0777) == 0755);
    CHECK(orig.st_size * 3 > 2 * 1024 * 1024 && orig.st_size * 2 < 2 * 1024 * 1024);   /* the A,B,A,C premise */
    CHECK_EQ_INT(cache_lookup(A, path, sizeof path), 0);
    CHECK_EQ_INT(count_files(real, ".part"), 0);              /* the temp name is gone */

    transfer("tests/bin/hello", "hello", X, 1, 0);           /* one byte flipped in transit */
    CHECK_EQ_INT(cache_lookup(X, path, sizeof path), -1);     /* rejected: nothing stored */
    CHECK_EQ_INT(count_files(real, ".part"), 0);
    CHECK_EQ_INT(g_stored_count, 1);                          /* no job released */
    transfer("tests/bin/hello", "hello", X, 0, 1);           /* announced size is wrong */
    CHECK_EQ_INT(cache_lookup(X, path, sizeof path), -1);
    CHECK_EQ_INT(count_files(real, ".part"), 0);

    /* a new BEGIN abandons an unfinished transfer */
    m_bin_begin_t half;
    memset(&half, 0, sizeof half);
    strcpy(half.hash, H1);
    strcpy(half.name, "half");
    half.size = 100;
    cache_on_bin_begin(&half);
    CHECK_EQ_INT(count_files(real, ".part"), 1);
    tick();
    transfer("tests/bin/pad_b", "pad_b", B, 0, 0);
    CHECK_EQ_INT(count_files(real, ".part"), 0);
    CHECK_EQ_INT(cache_lookup(B, path, sizeof path), 0);

    /* the same content under another name is stored once */
    tick();
    transfer("tests/bin/pad_a", "renamed_a", A, 0, 0);
    CHECK_EQ_INT(count_files(real, A), 1);
    CHECK_EQ_INT(count_files(real, "renamed_a"), 0);
    /* (that transfer counted as a USE of A: A is now newer than B) */

    /* ================= C6: LRU — spec §13: A, B, A, C with a 2 MB limit ================= */
    g_inv_count = 0;
    tick();
    CHECK_EQ_INT(cache_lookup(A, path, sizeof path), 0);
    cache_mark_used(path);                                    /* "A" again (a job started from it) */
    tick();
    transfer("tests/bin/pad_c", "pad_c", C, 0, 0);            /* 3 x 0.68 MB > 2 MB */
    CHECK_EQ_INT(cache_lookup(B, path, sizeof path), -1);     /* B evicted: least recently used */
    CHECK_EQ_INT(cache_lookup(A, path, sizeof path), 0);      /* A stays: used after B */
    CHECK_EQ_INT(cache_lookup(C, path, sizeof path), 0);      /* C stays: just stored (protected) */
    CHECK_EQ_INT(g_inv_count, 1);                             /* inventory sent after the eviction */
    CHECK_EQ_INT(g_last_inv_n, 2);
    CHECK(inv_has(A) && inv_has(C) && !inv_has(B));

    /* ================= C6: a binary a job uses is never evicted ================= */
    /* A is now the OLDEST file. Give it to a running job, then overflow again. */
    wjob_t *w = wjob_alloc(1);
    CHECK(w != NULL);
    strcpy(w->req.hash, A);
    w->phase = WJ_RUNNING;
    tick();
    transfer("tests/bin/pad_b", "pad_b", B, 0, 0);
    CHECK_EQ_INT(cache_lookup(A, path, sizeof path), 0);      /* in use: kept although oldest */
    CHECK_EQ_INT(cache_lookup(C, path, sizeof path), -1);     /* next-oldest went instead */
    CHECK_EQ_INT(cache_lookup(B, path, sizeof path), 0);
    wjob_free(w);

    /* nothing evictable at all: warn, keep everything, don't loop forever */
    setenv("OSN_CACHE_SIZE_MB", "0", 1);
    w = wjob_alloc(2);
    strcpy(w->req.hash, A);
    w->phase = WJ_RUNNING;
    g_inv_count = 0;
    cache_evict(B);                                           /* B protected, A in use */
    CHECK_EQ_INT(cache_lookup(A, path, sizeof path), 0);
    CHECK_EQ_INT(cache_lookup(B, path, sizeof path), 0);
    CHECK_EQ_INT(g_inv_count, 0);                             /* nothing evicted => no inventory */
    wjob_free(w);

    /* a worker that restarts: inventory = exactly what is on disk */
    setenv("OSN_CACHE_SIZE_MB", "2", 1);
    touch(real, "." H5 ".part");                              /* crash leftover */
    cache_send_inventory();
    CHECK_EQ_INT(g_last_inv_n, 2);
    CHECK(inv_has(A) && inv_has(B));
    CHECK_EQ_INT(count_files(real, ".part"), 0);

    CHECK_EQ_INT(rm_rf(root), 0);
    return CHECK_SUMMARY();
}

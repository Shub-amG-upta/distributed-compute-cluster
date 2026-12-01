/* Executable cache (spec §13): receive and verify binaries, store them
 * content-addressed with an atomic rename, LRU eviction by mtime, inventory. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cache.h"
#include "log.h"
#include "sha256.h"
#include "types.h"
#include "util.h"
#include "wjobs.h"

static cache_send_fn   g_send;
static cache_stored_fn g_on_stored;

void cache_init(cache_send_fn send, cache_stored_fn on_stored)
{
    g_send = send;
    g_on_stored = on_stored;
}

/* ======================= directory, limit, names ======================= */

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[OSN_PATH_MAX];
    if (strlcpy_osn(tmp, path, sizeof tmp) >= sizeof tmp) {
        errno = ENAMETOOLONG;
        return -1;
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, mode) < 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

const char *cache_dir(void)
{
    static char abs[OSN_PATH_MAX];
    const char *d = getenv("OSN_CACHE_DIR");
    if (d == NULL || d[0] == '\0')
        d = "cache";
    if (mkdir_p(d, 0755) < 0)
        return NULL;
    /* Absolute, because the job's child process chdir()s into its own directory;
     * a relative "cache/..." would then point to the wrong place. */
    char *full = realpath(d, NULL);
    if (full == NULL)
        return NULL;
    size_t len = strlcpy_osn(abs, full, sizeof abs);
    free(full);
    if (len >= sizeof abs) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return abs;
}

uint64_t cache_limit_bytes(void)
{
    uint32_t mb = DEFAULT_CACHE_MB;
    const char *e = getenv("OSN_CACHE_SIZE_MB");
    if (e != NULL && e[0] != '\0' && parse_u32(e, &mb) < 0)
        mb = DEFAULT_CACHE_MB;
    return (uint64_t)mb * 1024 * 1024;
}

static bool is_hash(const char *h)
{
    size_t i;
    for (i = 0; h[i]; i++) {
        char c = h[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return i == HASH_HEX_LEN;
}

/* The hash of a cache file name "<name>-<64 hex>", or NULL if it isn't one. */
static const char *name_hash(const char *name)
{
    size_t len = strlen(name);
    if (name[0] == '.' || len < HASH_HEX_LEN + 2 || name[len - HASH_HEX_LEN - 1] != '-')
        return NULL;
    const char *h = name + len - HASH_HEX_LEN;
    return is_hash(h) ? h : NULL;
}

void cache_sanitize_name(const char *in, char *out, size_t n)
{
    const char *base = strrchr(in, '/');
    base = base ? base + 1 : in;
    size_t j = 0;
    for (size_t i = 0; base[i] && j + 1 < n && j < 100; i++) {
        char c = base[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
        out[j++] = ok ? c : '_';
    }
    out[j] = '\0';
    if (out[0] == '.')
        out[0] = '_';                   /* a leading '.' would hide it like a temp file */
    if (out[0] == '\0')
        strlcpy_osn(out, "bin", n);
}

/* ======================= lookup, LRU use ======================= */

int cache_lookup(const char *hash, char *path_out, size_t n)
{
    if (hash == NULL || !is_hash(hash))
        return -1;
    const char *dir = cache_dir();
    if (dir == NULL)
        return -1;
    DIR *d = opendir(dir);
    if (d == NULL)
        return -1;
    int rc = -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *h = name_hash(e->d_name);
        if (h == NULL || strcmp(h, hash) != 0)
            continue;
        char path[OSN_PATH_MAX];
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= sizeof path)
            continue;
        struct stat st;
        /* lstat: only a real regular file counts, never a symlink to somewhere else */
        if (lstat(path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        if (strlcpy_osn(path_out, path, n) >= n)
            continue;
        rc = 0;
        break;
    }
    closedir(d);
    return rc;
}

void cache_mark_used(const char *path)
{
    /* LRU with file timestamps: "used" = a job started from it. Setting mtime to
     * now (UTIME_NOW, nanosecond resolution) makes the eviction order survive
     * worker restarts, and orders two uses within the same second correctly. */
    struct timespec now[2] = { { .tv_sec = 0, .tv_nsec = UTIME_NOW },
                               { .tv_sec = 0, .tv_nsec = UTIME_NOW } };
    if (utimensat(AT_FDCWD, path, now, 0) < 0)
        log_line("Cache: could not mark %s as used: %s", path, strerror(errno));
}

/* ======================= receiving ======================= */

static struct {
    bool       open;
    bool       bad;                     /* write error or too many bytes: reject at END */
    int        fd;
    char       hash[HASH_HEX_LEN + 1];
    char       name[128];
    uint64_t   expect, got;
    sha256_ctx ctx;
    char       part[OSN_PATH_MAX];      /* "<dir>/.<hash>.part" */
} g_x = { .fd = -1 };

static void drop_transfer(void)
{
    if (g_x.fd >= 0)
        close(g_x.fd);
    if (g_x.open)
        unlink(g_x.part);
    memset(&g_x, 0, sizeof g_x);
    g_x.fd = -1;
}

void cache_abort_transfer(void)
{
    if (g_x.open)
        log_line("Cache: abandoned unfinished transfer of %.8s...", g_x.hash);
    drop_transfer();
}

void cache_on_bin_begin(const m_bin_begin_t *m)
{
    if (g_x.open) {
        /* The previous transfer never ended (should not happen on one TCP stream). */
        log_line("Cache: abandoned unfinished transfer of %.8s...", g_x.hash);
        drop_transfer();
    }
    if (!is_hash(m->hash)) {
        log_line("Cache: rejected transfer with a malformed hash");
        return;
    }
    const char *dir = cache_dir();
    if (dir == NULL) {
        log_line("Cache: no cache directory: %s", strerror(errno));
        return;
    }
    /* Receive into a hidden temporary name. The real name appears only after
     * the content is verified, through an atomic rename(). */
    snprintf(g_x.part, sizeof g_x.part, "%s/.%s.part", dir, m->hash);
    g_x.fd = open(g_x.part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
    if (g_x.fd < 0) {
        log_line("Cache: cannot create %s: %s", g_x.part, strerror(errno));
        return;
    }
    g_x.open = true;
    strlcpy_osn(g_x.hash, m->hash, sizeof g_x.hash);
    cache_sanitize_name(m->name, g_x.name, sizeof g_x.name);
    g_x.expect = m->size;
    sha256_init(&g_x.ctx);
}

void cache_on_bin_chunk(const m_bin_chunk_t *m)
{
    if (!g_x.open || strcmp(m->hash, g_x.hash) != 0) {
        log_line("Cache: chunk for %.8s... outside its transfer; ignored", m->hash);
        return;
    }
    if (g_x.bad)
        return;
    if (g_x.got + m->len > g_x.expect) {
        g_x.bad = true;                 /* more bytes than announced */
        return;
    }
    const uint8_t *p = m->data;
    uint32_t left = m->len;
    while (left > 0) {                  /* write() may write less than asked */
        ssize_t w = write(g_x.fd, p, left);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            log_line("Cache: write failed for %.8s...: %s", g_x.hash, strerror(errno));
            g_x.bad = true;
            return;
        }
        p += w;
        left -= (uint32_t)w;
    }
    sha256_update(&g_x.ctx, m->data, m->len);
    g_x.got += m->len;
}

void cache_on_bin_end(const m_bin_end_t *m)
{
    if (!g_x.open || strcmp(m->hash, g_x.hash) != 0) {
        log_line("Cache: end of %.8s... outside its transfer; ignored", m->hash);
        return;
    }
    uint8_t digest[32];
    char hex[HASH_HEX_LEN + 1];
    sha256_final(&g_x.ctx, digest);
    sha256_hex(digest, hex);
    if (fchmod(g_x.fd, 0755) < 0)
        g_x.bad = true;
    if (close(g_x.fd) < 0)
        g_x.bad = true;
    g_x.fd = -1;

    if (g_x.bad || g_x.got != g_x.expect || strcmp(hex, g_x.hash) != 0) {
        /* Never store something that isn't exactly what was announced. A later
         * S_START_JOB for this hash produces a cache miss and a fresh transfer. */
        log_line("Cache: rejected %.8s... (hash/size mismatch)", g_x.hash);
        drop_transfer();
        return;
    }

    char hash[HASH_HEX_LEN + 1], existing[OSN_PATH_MAX];
    strlcpy_osn(hash, g_x.hash, sizeof hash);
    if (cache_lookup(hash, existing, sizeof existing) == 0) {
        /* Same content already cached (maybe under another name): keep one copy. */
        unlink(g_x.part);
        cache_mark_used(existing);
        log_line("Cache: %.8s... already cached as %s", hash, strrchr(existing, '/') + 1);
    } else {
        char final_name[256], final_path[OSN_PATH_MAX];
        snprintf(final_name, sizeof final_name, "%s-%s", g_x.name, hash);
        snprintf(final_path, sizeof final_path, "%s/%s", cache_dir(), final_name);
        /* rename() is atomic within one filesystem: at every moment the final
         * name either doesn't exist or holds the COMPLETE verified file. A crash
         * mid-transfer leaves only a ".part" file, deleted at the next scan. */
        if (rename(g_x.part, final_path) < 0) {
            log_line("Cache: rename to %s failed: %s", final_path, strerror(errno));
            drop_transfer();
            return;
        }
        log_line("Cache: stored %s (%llu bytes)", final_name, (unsigned long long)g_x.got);
    }
    memset(&g_x, 0, sizeof g_x);
    g_x.fd = -1;

    cache_evict(hash);                  /* never evicts what we just stored */
    if (g_on_stored != NULL)
        g_on_stored(hash);              /* start jobs that were waiting for it */
}

/* ======================= eviction ======================= */

typedef struct {
    char     name[256];
    char     hash[HASH_HEX_LEN + 1];
    uint64_t size;
    int64_t  mtime_ns;
    bool     gone;
} entry_t;

static int64_t mtime_ns(const struct stat *st)
{
#ifdef __APPLE__
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#endif
}

/* All cache files (not dotfiles). Returns a malloc'd array, count in *n. */
static entry_t *scan(const char *dir, int *n)
{
    *n = 0;
    DIR *d = opendir(dir);
    if (d == NULL)
        return NULL;
    int cap = 16;
    entry_t *v = malloc((size_t)cap * sizeof *v);
    struct dirent *e;
    while (v != NULL && (e = readdir(d)) != NULL) {
        const char *h = name_hash(e->d_name);
        if (h == NULL)
            continue;
        char path[OSN_PATH_MAX];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (lstat(path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        if (*n == cap) {
            cap *= 2;
            entry_t *nv = realloc(v, (size_t)cap * sizeof *v);
            if (nv == NULL)
                break;
            v = nv;
        }
        entry_t *x = &v[(*n)++];
        strlcpy_osn(x->name, e->d_name, sizeof x->name);
        strlcpy_osn(x->hash, h, sizeof x->hash);
        x->size = (uint64_t)st.st_size;
        x->mtime_ns = mtime_ns(&st);
        x->gone = false;
    }
    closedir(d);
    return v;
}

/* Is a job using this binary now, or waiting for it? */
static bool in_use(const char *hash)
{
    int it = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL)
        if (strcmp(w->req.hash, hash) == 0)
            return true;
    return false;
}

void cache_evict(const char *protect_hash)
{
    const char *dir = cache_dir();
    if (dir == NULL)
        return;
    int n;
    entry_t *v = scan(dir, &n);
    if (v == NULL)
        return;
    uint64_t total = 0, limit = cache_limit_bytes();
    for (int i = 0; i < n; i++)
        total += v[i].size;

    int evicted = 0;
    while (total > limit) {
        /* Least recently used = oldest mtime. Equal mtimes (two uses within one
         * filesystem timestamp tick) are ordered by name, so it's deterministic. */
        int victim = -1;
        for (int i = 0; i < n; i++) {
            if (v[i].gone || (protect_hash && strcmp(v[i].hash, protect_hash) == 0) || in_use(v[i].hash))
                continue;
            if (victim < 0 || v[i].mtime_ns < v[victim].mtime_ns ||
                (v[i].mtime_ns == v[victim].mtime_ns && strcmp(v[i].name, v[victim].name) < 0))
                victim = i;
        }
        if (victim < 0) {
            log_line("Cache: %llu MB used, over the %llu MB limit, but everything left is in use",
                     (unsigned long long)(total >> 20), (unsigned long long)(limit >> 20));
            break;
        }
        char path[OSN_PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, v[victim].name);
        if (unlink(path) == 0) {
            log_line("Cache: evicted %s (LRU)", v[victim].name);
            evicted++;
        }
        v[victim].gone = true;
        total -= v[victim].size;
    }
    free(v);
    /* Spec §13: "After an eviction, tell the scheduler what the worker still has." */
    if (evicted > 0)
        cache_send_inventory();
}

/* ======================= inventory ======================= */

void cache_send_inventory(void)
{
    const char *dir = cache_dir();
    m_cache_inv_t *inv = calloc(1, sizeof *inv);   /* ~66 KB: too big for the stack */
    if (inv == NULL)
        return;
    if (dir != NULL) {
        /* Remove leftovers of transfers that never finished (worker crashed or
         * lost the connection), except the transfer in progress right now. */
        DIR *d = opendir(dir);
        if (d != NULL) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                size_t len = strlen(e->d_name);
                if (e->d_name[0] != '.' || len < 6 || strcmp(e->d_name + len - 5, ".part") != 0)
                    continue;
                char path[OSN_PATH_MAX];
                snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
                if (g_x.open && strcmp(path, g_x.part) == 0)
                    continue;
                unlink(path);
            }
            closedir(d);
        }
        int n;
        entry_t *v = scan(dir, &n);
        for (int i = 0; v != NULL && i < n && inv->n < MAX_INV_HASHES; i++) {
            bool dup = false;          /* the same hash under two names: list it once */
            for (int k = 0; k < inv->n; k++)
                if (strcmp(inv->hash[k], v[i].hash) == 0)
                    dup = true;
            if (!dup)
                strlcpy_osn(inv->hash[inv->n++], v[i].hash, sizeof inv->hash[0]);
        }
        free(v);
    }
    if (g_send != NULL)
        g_send(MSG_W_CACHE_INV, inv);
    free(inv);
}

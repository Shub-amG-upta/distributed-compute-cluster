/* Executable cache — lookup only (C2). C6 completes it. */
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cache.h"
#include "types.h"
#include "util.h"

/* mkdir -p: create every missing component of path. */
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
    char *full = realpath(d, NULL);          /* malloc'd, any length */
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
        const char *name = e->d_name;
        size_t len = strlen(name);
        /* skip dotfiles (".<hash>.part" temp files from C6) and too-short names */
        if (name[0] == '.' || len < HASH_HEX_LEN + 2)
            continue;
        if (name[len - HASH_HEX_LEN - 1] != '-' || strcmp(name + len - HASH_HEX_LEN, hash) != 0)
            continue;
        char path[OSN_PATH_MAX];
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, name) >= sizeof path)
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

/* Unit tests for the executable cache (src/worker/cache.c).
 * C2: cache_dir() and cache_lookup(). C6 adds receiving, LRU and inventory tests. */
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

#define H1 "1111111111111111111111111111111111111111111111111111111111111111"
#define H2 "2222222222222222222222222222222222222222222222222222222222222222"
#define H3 "3333333333333333333333333333333333333333333333333333333333333333"
#define H4 "4444444444444444444444444444444444444444444444444444444444444444"
#define H5 "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789"

static void touch(const char *dir, const char *name)
{
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd >= 0)
        close(fd);
}

int main(void)
{
    char root[128], dir[256], path[1024], p[1024];
    snprintf(root, sizeof root, "/tmp/osn_c2cache_%d", (int)getpid());
    snprintf(dir, sizeof dir, "%s/nested/cache", root);
    setenv("OSN_CACHE_DIR", dir, 1);

    /* mkdir -p on first use */
    const char *d = cache_dir();
    CHECK(d != NULL);
    struct stat st;
    CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(d != NULL && d[0] == '/');

    /* the real directory name may differ (/tmp -> /private/tmp on macOS) */
    const char *real = d ? d : dir;
    touch(real, "hello-" H1);
    touch(real, "." H2 ".part");                   /* C6 temp file: never a hit */
    snprintf(p, sizeof p, "%s/dir-%s", real, H3);
    mkdir(p, 0755);                                /* a directory is not a binary */
    snprintf(p, sizeof p, "%s/link-%s", real, H4);
    CHECK(symlink("/bin/sh", p) == 0);             /* a symlink is not trusted */
    touch(real, "my_prog.v2-" H5);

    CHECK_EQ_INT(cache_lookup(H1, path, sizeof path), 0);
    snprintf(p, sizeof p, "%s/hello-%s", real, H1);
    CHECK_EQ_STR(path, p);
    CHECK_EQ_INT(cache_lookup(H5, path, sizeof path), 0);
    CHECK(strstr(path, "my_prog.v2-" H5) != NULL);

    CHECK_EQ_INT(cache_lookup(H2, path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup(H3, path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup(H4, path, sizeof path), -1);

    /* malformed hashes never match anything */
    CHECK_EQ_INT(cache_lookup("", path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup("1111", path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup("ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789", path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup(H1 "0", path, sizeof path), -1);
    CHECK_EQ_INT(cache_lookup("../../../../etc/passwd", path, sizeof path), -1);

    /* path_out too small => not found (never a truncated path) */
    char tiny[16];
    CHECK_EQ_INT(cache_lookup(H1, tiny, sizeof tiny), -1);

    /* a relative OSN_CACHE_DIR becomes absolute (the job's child chdir()s away) */
    char cwd[1024];
    CHECK(getcwd(cwd, sizeof cwd) != NULL);
    CHECK_EQ_INT(chdir(root), 0);
    setenv("OSN_CACHE_DIR", "rel/c", 1);
    d = cache_dir();
    CHECK(d != NULL && d[0] == '/' && strstr(d, "/rel/c") != NULL);
    CHECK_EQ_INT(chdir(cwd), 0);

    CHECK_EQ_INT(rm_rf(root), 0);
    return CHECK_SUMMARY();
}

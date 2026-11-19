#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int64_t now_ms(void)
{
    struct timespec ts;
    /* CLOCK_MONOTONIC: time since some fixed point, unaffected by NTP or the user
     * changing the date. Perfect for "has 2 s passed?" questions. */
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void wall_hms(char out[9])
{
    time_t t = time(NULL);
    struct tm tm;
    /* localtime_r is the thread-safe variant (localtime uses a static buffer). */
    localtime_r(&t, &tm);
    strftime(out, 9, "%H:%M:%S", &tm);
}

int parse_u32(const char *s, uint32_t *out)
{
    if (s == NULL || *s == '\0')
        return -1;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == NULL || *end != '\0' || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "fatal: out of memory (malloc %zu)\n", n);
        abort();
    }
    return p;
}

void *xcalloc(size_t a, size_t b)
{
    void *p = calloc(a ? a : 1, b ? b : 1);
    if (!p) {
        fprintf(stderr, "fatal: out of memory (calloc %zu x %zu)\n", a, b);
        abort();
    }
    return p;
}

void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "fatal: out of memory (realloc %zu)\n", n);
        abort();
    }
    return q;
}

size_t strlcpy_osn(char *dst, const char *src, size_t dstsz)
{
    size_t len = strlen(src);
    if (dstsz > 0) {
        size_t n = len < dstsz - 1 ? len : dstsz - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}

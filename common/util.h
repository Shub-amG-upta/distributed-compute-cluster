/* Small helpers shared by every program. */
#ifndef OSN_UTIL_H
#define OSN_UTIL_H
#include <stddef.h>
#include <stdint.h>

/* Milliseconds from CLOCK_MONOTONIC. Use it for durations and timeouts:
 * unlike wall-clock time it never jumps when the system clock is changed. */
int64_t now_ms(void);

/* Local wall-clock time as "HH:MM:SS" (24-hour) for log timestamps. */
void wall_hms(char out[9]);

/* Parse a clean unsigned decimal ("42"). Returns 0 on success, -1 if empty,
 * contains anything but digits, or overflows 32 bits. */
int parse_u32(const char *s, uint32_t *out);

/* Allocation wrappers: print an error and abort() on out-of-memory. */
void *xmalloc(size_t n);
void *xcalloc(size_t a, size_t b);
void *xrealloc(void *p, size_t n);

/* Copy src into dst (size dstsz), always NUL-terminating when dstsz > 0.
 * Returns strlen(src) so callers can detect truncation (ret >= dstsz). */
size_t strlcpy_osn(char *dst, const char *src, size_t dstsz);

#endif

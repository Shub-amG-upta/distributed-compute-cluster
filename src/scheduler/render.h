/* Text rendering for client replies (Track A, A3): a growable string builder
 * plus the `nodes` and `status` renderers. The scheduler composes complete
 * lines; the client prints them verbatim (docs/00-base.md §7.6). */
#ifndef OSN_RENDER_H
#define OSN_RENDER_H
#include <stddef.h>
#include "types.h"

/* A string that grows as needed: sb_printf never truncates. */
typedef struct { char *buf; size_t len, cap; } sb_t;

void  sb_init(sb_t *sb);
void  sb_printf(sb_t *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *sb_take(sb_t *sb);          /* returns the malloc'd string (never NULL); sb is reset */

/* All renderers return a malloc'd, NUL-terminated string of complete lines
 * ending in '\n'. The caller frees it. */
char *render_nodes(void);
char *render_status(const job_t *job);
char *render_crons(void);

#endif /* OSN_RENDER_H */

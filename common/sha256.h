/* SHA-256 (FIPS 180-4), self-contained. Used to identify binaries by content (spec §13). */
#ifndef OSN_SHA256_H
#define OSN_SHA256_H
#include <stddef.h>
#include <stdint.h>
#include "types.h"

typedef struct {
    uint32_t h[8];      /* running hash state */
    uint64_t bits;      /* total message length so far, in bits */
    uint8_t  buf[64];   /* partial block not yet compressed */
    size_t   buflen;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t n);
void sha256_final(sha256_ctx *c, uint8_t out[32]);
void sha256_hex(const uint8_t digest[32], char hex[HASH_HEX_LEN + 1]);   /* lowercase */

/* Hash a whole file, streaming it in 64 KiB reads. 0 on success, -1 on error (errno set). */
int sha256_file(const char *path, char hex[HASH_HEX_LEN + 1], uint64_t *size_out);

#endif

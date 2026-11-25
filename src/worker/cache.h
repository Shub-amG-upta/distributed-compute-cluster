/* The worker's executable cache (spec §13). C2 only needs to find a cached
 * binary; C6 adds receiving, verification, LRU eviction and the inventory. */
#ifndef OSN_CACHE_H
#define OSN_CACHE_H
#include <stddef.h>

/* Absolute path of the cache directory: $OSN_CACHE_DIR, or "cache" relative to
 * the worker's working directory (spec §13). Created (mkdir -p) if missing.
 * Returns NULL if it can't be created. */
const char *cache_dir(void);

/* Find the cached binary for a SHA-256 hash (64 lowercase hex digits). Cache
 * files are named "<sanitized basename>-<hash>" (decision 18). On success the
 * absolute path is written to path_out and 0 is returned; -1 if not cached (or
 * the hash is malformed). */
int cache_lookup(const char *hash, char *path_out, size_t n);

#endif

/* The worker's executable cache (spec §13).
 *
 * Content-addressed: every binary is stored as "<sanitized name>-<sha256 hex>" in
 * the cache directory, so two different programs called "hello" never collide and
 * one program sent under two names is stored once. LRU order lives in the files'
 * mtimes, so it survives worker restarts. */
#ifndef OSN_CACHE_H
#define OSN_CACHE_H
#include <stddef.h>
#include <stdint.h>
#include "protocol.h"

/* How the cache talks to the rest of the worker. main.c passes wconn_send and
 * jobs_on_binary_stored; tests/unit/test_cache.c passes recorders. */
typedef int  (*cache_send_fn)(uint16_t type, const void *msg);
typedef void (*cache_stored_fn)(const char *hash);
void cache_init(cache_send_fn send, cache_stored_fn on_stored);

/* Absolute path of the cache directory: $OSN_CACHE_DIR, or "cache" relative to
 * the worker's working directory (spec §13). Created (mkdir -p) if missing.
 * Returns NULL if it can't be created. */
const char *cache_dir(void);

/* Size limit in bytes: $OSN_CACHE_SIZE_MB, default DEFAULT_CACHE_MB. */
uint64_t cache_limit_bytes(void);

/* Find the cached binary for a SHA-256 hash (64 lowercase hex digits). On success
 * the absolute path is written to path_out and 0 is returned; -1 if not cached
 * (or the hash is malformed). */
int cache_lookup(const char *hash, char *path_out, size_t n);

/* LRU "use": set the file's mtime to now (a job is starting from it). */
void cache_mark_used(const char *path);

/* Receiving a binary (one transfer at a time; the scheduler sends them in order). */
void cache_on_bin_begin(const m_bin_begin_t *m);
void cache_on_bin_chunk(const m_bin_chunk_t *m);
void cache_on_bin_end(const m_bin_end_t *m);
void cache_abort_transfer(void);          /* connection lost mid-transfer */

/* Evict least-recently-used files until the cache fits its limit. Never evicts
 * protect_hash (may be NULL) or a binary an active job uses or waits for.
 * If anything was evicted, sends W_CACHE_INV with what is left. */
void cache_evict(const char *protect_hash);

/* Scan the cache dir (deleting leftover ".<hash>.part" files) and send W_CACHE_INV
 * with every cached hash. Called after every (re)registration (spec §13). */
void cache_send_inventory(void);

/* "my prog!" -> "my_prog_": basename only, [A-Za-z0-9._-] kept, others '_', no
 * leading '.', at most 100 chars, never empty. */
void cache_sanitize_name(const char *in, char *out, size_t n);

#endif

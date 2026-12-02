/* Ordered outbound queue per worker: checkpoints, binaries, START_JOB and
 * KILL_JOB all leave through it, in FIFO order (Track A, A6).
 *
 * Binaries are streamed as S_BIN_BEGIN, S_BIN_CHUNK (<= 64 KB each), S_BIN_END,
 * and only while the worker's connection has less than XFER_LOW_WATER bytes
 * waiting to be sent (flow control): the scheduler never holds a whole file in
 * memory and never spends long on one transfer in a single loop iteration. */
#ifndef OSN_TRANSFER_H
#define OSN_TRANSFER_H
#include <stdbool.h>
#include <stdint.h>

#define XFER_LOW_WATER (256u * 1024u)

/* Encode a message now (its pointers need not stay valid) and queue it. */
void xfer_enqueue_msg(int32_t wid, uint16_t type, const void *msg);

/* Queue a file transfer. path = file to read; display_path = how logs name it;
 * hash/size = what was computed at submit time; name = the binary's file name. */
void xfer_enqueue_file(int32_t wid, uint32_t job_id, const char *path, const char *display_path,
                       const char *hash, const char *name, uint64_t size);

/* Move queued items into the worker's connection while it has room. */
void xfer_pump(int32_t wid);
void xfer_pump_all(void);

/* True if items are waiting for this worker (the loop then asks for POLLOUT). */
bool xfer_pending(int32_t wid);

/* The worker's connection is gone: free its queue and close any open file. */
void xfer_drop_worker(int32_t wid);

#endif /* OSN_TRANSFER_H */

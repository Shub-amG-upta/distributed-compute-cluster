/* Worker-wide configuration, filled once by main.c at startup and read by the
 * other worker modules (wconn.c for registration, jobs.c/sandbox.c from C2 on).
 * Nothing here changes after startup, so plain globals are fine: the worker is
 * single-threaded (docs/00-base.md §1). */
#ifndef OSN_WORKER_H
#define OSN_WORKER_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    /* scheduler address given on the command line ("" / 0 if none) */
    char     fallback_ip[64];
    uint16_t fallback_port;
    uint16_t discovery_port;     /* -discovery-port, default 9999 (used from C5) */

    /* what we advertise in W_REGISTER, AFTER clamping to the real machine */
    uint32_t cores, ram_mb, gpus;

    long     online_cpus;        /* sysconf(_SC_NPROCESSORS_ONLN), for cpu_load */

    /* privilege dropping (C2). Looked up once, before any fork(). */
    bool     as_root;
    uid_t    nobody_uid;
    gid_t    nobody_gid;
} worker_cfg_t;

extern worker_cfg_t g_cfg;   /* defined in main.c */

#endif

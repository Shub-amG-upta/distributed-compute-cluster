#ifndef OSN_PROTOCOL_H
#define OSN_PROTOCOL_H
#include "types.h"

#define PROTO_VERSION    1
#define FRAME_HDR_BYTES  8

enum {
    /* worker -> scheduler */
    MSG_W_REGISTER     = 0x0101,
    MSG_W_HEARTBEAT    = 0x0102,
    MSG_W_CACHE_INV    = 0x0103,
    MSG_W_JOB_STARTED  = 0x0104,
    MSG_W_JOB_OUTPUT   = 0x0105,
    MSG_W_JOB_DONE     = 0x0106,
    MSG_W_CHECKPOINT   = 0x0107,
    MSG_W_CACHE_MISS   = 0x0108,
    MSG_W_DRAIN        = 0x0109,   /* empty payload */
    MSG_W_BYE          = 0x010A,
    /* scheduler -> worker */
    MSG_S_REGISTER_ACK = 0x0201,
    MSG_S_BIN_BEGIN    = 0x0202,
    MSG_S_BIN_CHUNK    = 0x0203,
    MSG_S_BIN_END      = 0x0204,
    MSG_S_CKPT_PUT     = 0x0205,
    MSG_S_START_JOB    = 0x0206,
    MSG_S_KILL_JOB     = 0x0207,
    /* client -> scheduler */
    MSG_C_HELLO        = 0x0301,
    MSG_C_NODES        = 0x0302,   /* empty payload */
    MSG_C_STATUS       = 0x0303,
    MSG_C_SUBMIT       = 0x0304,
    MSG_C_LOGS         = 0x0305,
    MSG_C_LOGS_STOP    = 0x0306,
    MSG_C_CANCEL       = 0x0307,
    MSG_C_MIGRATE      = 0x0308,
    MSG_C_CRONS        = 0x0309,   /* empty payload */
    MSG_C_CANCEL_CRON  = 0x030A,
    /* scheduler -> client */
    MSG_S_HELLO_ACK    = 0x0401,
    MSG_S_REPLY        = 0x0402,
    MSG_S_EVENT        = 0x0403,
    MSG_S_LOG_DATA     = 0x0404,
    MSG_S_LOG_END      = 0x0405,
};

enum { REPLY_OK = 0, REPLY_ERR = 1, REPLY_QUEUE_FULL = 2 };
enum { BYE_DRAINED = 0, BYE_SHUTDOWN = 1 };

#define MAX_INV_HASHES 1024

/* ---- worker -> scheduler ---- */
typedef struct { uint32_t cores, ram_mb, gpus; char hostname[64]; } m_register_t;
typedef struct { uint32_t job_id; telemetry_t t; } m_tel_entry_t;
typedef struct { uint32_t cpu_load, njobs; uint16_t ntel; m_tel_entry_t tel[MAX_JOBS_PER_WORKER]; } m_heartbeat_t;
typedef struct { uint16_t n; char hash[MAX_INV_HASHES][HASH_HEX_LEN + 1]; } m_cache_inv_t;
typedef struct { uint32_t job_id; int32_t pid; } m_job_started_t;
typedef struct { uint32_t job_id; const uint8_t *data; uint32_t len; } m_job_output_t;
typedef struct {
    uint32_t job_id;
    uint8_t  result;        /* job_result_t */
    uint8_t  end_reason;    /* end_reason_t */
    int32_t  exit_code, term_signal;
    uint64_t peak_rss_kb, cpu_ms;
    char     diagnosis[256];
} m_job_done_t;
typedef struct { uint32_t job_id; const uint8_t *data; uint32_t len; } m_checkpoint_t;
typedef struct { uint32_t job_id; char hash[HASH_HEX_LEN + 1]; } m_cache_miss_t;
typedef struct { uint8_t reason; } m_bye_t;

/* ---- scheduler -> worker ---- */
typedef struct { uint32_t worker_id; } m_register_ack_t;
typedef struct { char hash[HASH_HEX_LEN + 1]; char name[256]; uint64_t size; } m_bin_begin_t;
typedef struct { char hash[HASH_HEX_LEN + 1]; const uint8_t *data; uint32_t len; } m_bin_chunk_t;
typedef struct { char hash[HASH_HEX_LEN + 1]; } m_bin_end_t;
typedef struct { uint32_t job_id, seq; const uint8_t *data; uint32_t len; } m_ckpt_put_t;
typedef struct {
    uint32_t job_id, attempt;
    char     cmd[OSN_PATH_MAX];       /* bare command name, or the binary's file name */
    char     hash[HASH_HEX_LEN + 1];  /* "" for bare commands */
    uint32_t cores, ram_mb, time_s, gpus;
    uint8_t  has_ckpt;                /* 1 if an S_CKPT_PUT for this job was sent just before */
} m_start_job_t;
typedef struct { uint32_t job_id; uint8_t reason; /* kill_reason_t */ } m_kill_job_t;

/* ---- client -> scheduler ---- */
typedef struct { char username[USERNAME_MAX]; } m_hello_t;
typedef struct { uint32_t job_id; } m_job_ref_t;   /* C_STATUS, C_CANCEL, C_MIGRATE, C_LOGS_STOP */
typedef struct {
    char     path[OSN_PATH_MAX];       /* absolute (client called realpath) or bare name */
    uint32_t cores, ram_mb, time_s, prio, gpus;
    uint8_t  preemptible;
    uint32_t group, every_s;           /* 0 = not given */
    char     depends[512];             /* raw "-depends-on" text, e.g. "1,2,g3"; "" = none */
} m_submit_t;
typedef struct { uint32_t job_id; uint8_t follow; } m_logs_t;
typedef struct { uint32_t template_id; } m_cancel_cron_t;

/* ---- scheduler -> client ---- */
typedef struct { uint8_t ok; char message[256]; } m_hello_ack_t;
typedef struct {
    uint16_t       req_type;   /* the MSG_C_* this answers */
    uint8_t        status;     /* REPLY_OK / REPLY_ERR / REPLY_QUEUE_FULL */
    uint32_t       value;      /* job id / template id when relevant, else 0 */
    const uint8_t *text;       /* blob: complete lines the client prints verbatim */
    uint32_t       text_len;
} m_reply_t;
typedef struct { char text[1024]; } m_event_t;     /* client prints "[Event] " + text */
typedef struct { uint32_t job_id; const uint8_t *data; uint32_t len; } m_log_data_t;
typedef struct { uint32_t job_id; char footer[256]; } m_log_end_t;

#endif /* OSN_PROTOCOL_H */

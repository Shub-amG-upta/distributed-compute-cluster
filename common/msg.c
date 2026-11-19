#include "msg.h"

#include <string.h>

/* ------------------------------------------------------------------------
 * Each case lists the fields in EXACTLY the order of docs/00-base.md §7.4.
 * tests/fakes/osnwire.py mirrors this table; tests/golden/ proves they agree.
 * ------------------------------------------------------------------------ */

static void enc_tel(wbuf_t *w, const telemetry_t *t)
{
    wb_u64(w, t->rss_kb);
    wb_u64(w, t->peak_rss_kb);
    wb_u64(w, t->minflt);
    wb_u64(w, t->majflt);
    wb_u64(w, t->cpu_ms);
}

static void dec_tel(rbuf_t *r, telemetry_t *t)
{
    t->rss_kb = rb_u64(r);
    t->peak_rss_kb = rb_u64(r);
    t->minflt = rb_u64(r);
    t->majflt = rb_u64(r);
    t->cpu_ms = rb_u64(r);
}

int msg_encode(uint16_t type, const void *mv, wbuf_t *w)
{
    switch (type) {
    /* ---------------- worker -> scheduler ---------------- */
    case MSG_W_REGISTER: {
        const m_register_t *m = mv;
        wb_u32(w, m->cores); wb_u32(w, m->ram_mb); wb_u32(w, m->gpus);
        wb_str(w, m->hostname);
        break;
    }
    case MSG_W_HEARTBEAT: {
        const m_heartbeat_t *m = mv;
        if (m->ntel > MAX_JOBS_PER_WORKER) return -1;
        wb_u32(w, m->cpu_load); wb_u32(w, m->njobs);
        wb_u16(w, m->ntel);
        for (int i = 0; i < m->ntel; i++) {
            wb_u32(w, m->tel[i].job_id);
            enc_tel(w, &m->tel[i].t);
        }
        break;
    }
    case MSG_W_CACHE_INV: {
        const m_cache_inv_t *m = mv;
        if (m->n > MAX_INV_HASHES) return -1;
        wb_u16(w, m->n);
        for (int i = 0; i < m->n; i++)
            wb_str(w, m->hash[i]);
        break;
    }
    case MSG_W_JOB_STARTED: {
        const m_job_started_t *m = mv;
        wb_u32(w, m->job_id); wb_i32(w, m->pid);
        break;
    }
    case MSG_W_JOB_OUTPUT: {
        const m_job_output_t *m = mv;
        wb_u32(w, m->job_id); wb_blob(w, m->data, m->len);
        break;
    }
    case MSG_W_JOB_DONE: {
        const m_job_done_t *m = mv;
        wb_u32(w, m->job_id); wb_u8(w, m->result); wb_u8(w, m->end_reason);
        wb_i32(w, m->exit_code); wb_i32(w, m->term_signal);
        wb_u64(w, m->peak_rss_kb); wb_u64(w, m->cpu_ms);
        wb_str(w, m->diagnosis);
        break;
    }
    case MSG_W_CHECKPOINT: {
        const m_checkpoint_t *m = mv;
        wb_u32(w, m->job_id); wb_blob(w, m->data, m->len);
        break;
    }
    case MSG_W_CACHE_MISS: {
        const m_cache_miss_t *m = mv;
        wb_u32(w, m->job_id); wb_str(w, m->hash);
        break;
    }
    case MSG_W_DRAIN:
        break;
    case MSG_W_BYE: {
        const m_bye_t *m = mv;
        wb_u8(w, m->reason);
        break;
    }
    /* ---------------- scheduler -> worker ---------------- */
    case MSG_S_REGISTER_ACK: {
        const m_register_ack_t *m = mv;
        wb_u32(w, m->worker_id);
        break;
    }
    case MSG_S_BIN_BEGIN: {
        const m_bin_begin_t *m = mv;
        wb_str(w, m->hash); wb_str(w, m->name); wb_u64(w, m->size);
        break;
    }
    case MSG_S_BIN_CHUNK: {
        const m_bin_chunk_t *m = mv;
        wb_str(w, m->hash); wb_blob(w, m->data, m->len);
        break;
    }
    case MSG_S_BIN_END: {
        const m_bin_end_t *m = mv;
        wb_str(w, m->hash);
        break;
    }
    case MSG_S_CKPT_PUT: {
        const m_ckpt_put_t *m = mv;
        wb_u32(w, m->job_id); wb_u32(w, m->seq); wb_blob(w, m->data, m->len);
        break;
    }
    case MSG_S_START_JOB: {
        const m_start_job_t *m = mv;
        wb_u32(w, m->job_id); wb_u32(w, m->attempt);
        wb_str(w, m->cmd); wb_str(w, m->hash);
        wb_u32(w, m->cores); wb_u32(w, m->ram_mb); wb_u32(w, m->time_s); wb_u32(w, m->gpus);
        wb_u8(w, m->has_ckpt);
        break;
    }
    case MSG_S_KILL_JOB: {
        const m_kill_job_t *m = mv;
        wb_u32(w, m->job_id); wb_u8(w, m->reason);
        break;
    }
    /* ---------------- client -> scheduler ---------------- */
    case MSG_C_HELLO: {
        const m_hello_t *m = mv;
        wb_str(w, m->username);
        break;
    }
    case MSG_C_NODES:
    case MSG_C_CRONS:
        break;
    case MSG_C_STATUS:
    case MSG_C_CANCEL:
    case MSG_C_MIGRATE:
    case MSG_C_LOGS_STOP: {
        const m_job_ref_t *m = mv;
        wb_u32(w, m->job_id);
        break;
    }
    case MSG_C_SUBMIT: {
        const m_submit_t *m = mv;
        wb_str(w, m->path);
        wb_u32(w, m->cores); wb_u32(w, m->ram_mb); wb_u32(w, m->time_s);
        wb_u32(w, m->prio); wb_u32(w, m->gpus);
        wb_u8(w, m->preemptible);
        wb_u32(w, m->group); wb_u32(w, m->every_s);
        wb_str(w, m->depends);
        break;
    }
    case MSG_C_LOGS: {
        const m_logs_t *m = mv;
        wb_u32(w, m->job_id); wb_u8(w, m->follow);
        break;
    }
    case MSG_C_CANCEL_CRON: {
        const m_cancel_cron_t *m = mv;
        wb_u32(w, m->template_id);
        break;
    }
    /* ---------------- scheduler -> client ---------------- */
    case MSG_S_HELLO_ACK: {
        const m_hello_ack_t *m = mv;
        wb_u8(w, m->ok); wb_str(w, m->message);
        break;
    }
    case MSG_S_REPLY: {
        const m_reply_t *m = mv;
        wb_u16(w, m->req_type); wb_u8(w, m->status); wb_u32(w, m->value);
        wb_blob(w, m->text, m->text_len);
        break;
    }
    case MSG_S_EVENT: {
        const m_event_t *m = mv;
        wb_str(w, m->text);
        break;
    }
    case MSG_S_LOG_DATA: {
        const m_log_data_t *m = mv;
        wb_u32(w, m->job_id); wb_blob(w, m->data, m->len);
        break;
    }
    case MSG_S_LOG_END: {
        const m_log_end_t *m = mv;
        wb_u32(w, m->job_id); wb_str(w, m->footer);
        break;
    }
    default:
        return -1;
    }
    return w->err ? -1 : 0;
}

#define STR(r, field) rb_str((r), (field), sizeof(field))

int msg_decode(uint16_t type, const uint8_t *p, uint32_t len, void *mv)
{
    rbuf_t rr, *r = &rr;
    rb_init(r, p, len);

    switch (type) {
    case MSG_W_REGISTER: {
        m_register_t *m = mv;
        m->cores = rb_u32(r); m->ram_mb = rb_u32(r); m->gpus = rb_u32(r);
        STR(r, m->hostname);
        break;
    }
    case MSG_W_HEARTBEAT: {
        m_heartbeat_t *m = mv;
        m->cpu_load = rb_u32(r); m->njobs = rb_u32(r);
        m->ntel = rb_u16(r);
        if (m->ntel > MAX_JOBS_PER_WORKER) return -1;
        for (int i = 0; i < m->ntel && !r->err; i++) {
            m->tel[i].job_id = rb_u32(r);
            dec_tel(r, &m->tel[i].t);
        }
        break;
    }
    case MSG_W_CACHE_INV: {
        m_cache_inv_t *m = mv;
        m->n = rb_u16(r);
        if (m->n > MAX_INV_HASHES) return -1;
        for (int i = 0; i < m->n && !r->err; i++)
            STR(r, m->hash[i]);
        break;
    }
    case MSG_W_JOB_STARTED: {
        m_job_started_t *m = mv;
        m->job_id = rb_u32(r); m->pid = rb_i32(r);
        break;
    }
    case MSG_W_JOB_OUTPUT: {
        m_job_output_t *m = mv;
        m->job_id = rb_u32(r); rb_blob(r, &m->data, &m->len);
        break;
    }
    case MSG_W_JOB_DONE: {
        m_job_done_t *m = mv;
        m->job_id = rb_u32(r); m->result = rb_u8(r); m->end_reason = rb_u8(r);
        m->exit_code = rb_i32(r); m->term_signal = rb_i32(r);
        m->peak_rss_kb = rb_u64(r); m->cpu_ms = rb_u64(r);
        STR(r, m->diagnosis);
        break;
    }
    case MSG_W_CHECKPOINT: {
        m_checkpoint_t *m = mv;
        m->job_id = rb_u32(r); rb_blob(r, &m->data, &m->len);
        break;
    }
    case MSG_W_CACHE_MISS: {
        m_cache_miss_t *m = mv;
        m->job_id = rb_u32(r); STR(r, m->hash);
        break;
    }
    case MSG_W_DRAIN:
        break;
    case MSG_W_BYE: {
        m_bye_t *m = mv;
        m->reason = rb_u8(r);
        break;
    }
    case MSG_S_REGISTER_ACK: {
        m_register_ack_t *m = mv;
        m->worker_id = rb_u32(r);
        break;
    }
    case MSG_S_BIN_BEGIN: {
        m_bin_begin_t *m = mv;
        STR(r, m->hash); STR(r, m->name); m->size = rb_u64(r);
        break;
    }
    case MSG_S_BIN_CHUNK: {
        m_bin_chunk_t *m = mv;
        STR(r, m->hash); rb_blob(r, &m->data, &m->len);
        break;
    }
    case MSG_S_BIN_END: {
        m_bin_end_t *m = mv;
        STR(r, m->hash);
        break;
    }
    case MSG_S_CKPT_PUT: {
        m_ckpt_put_t *m = mv;
        m->job_id = rb_u32(r); m->seq = rb_u32(r); rb_blob(r, &m->data, &m->len);
        break;
    }
    case MSG_S_START_JOB: {
        m_start_job_t *m = mv;
        m->job_id = rb_u32(r); m->attempt = rb_u32(r);
        STR(r, m->cmd); STR(r, m->hash);
        m->cores = rb_u32(r); m->ram_mb = rb_u32(r); m->time_s = rb_u32(r); m->gpus = rb_u32(r);
        m->has_ckpt = rb_u8(r);
        break;
    }
    case MSG_S_KILL_JOB: {
        m_kill_job_t *m = mv;
        m->job_id = rb_u32(r); m->reason = rb_u8(r);
        break;
    }
    case MSG_C_HELLO: {
        m_hello_t *m = mv;
        STR(r, m->username);
        break;
    }
    case MSG_C_NODES:
    case MSG_C_CRONS:
        break;
    case MSG_C_STATUS:
    case MSG_C_CANCEL:
    case MSG_C_MIGRATE:
    case MSG_C_LOGS_STOP: {
        m_job_ref_t *m = mv;
        m->job_id = rb_u32(r);
        break;
    }
    case MSG_C_SUBMIT: {
        m_submit_t *m = mv;
        STR(r, m->path);
        m->cores = rb_u32(r); m->ram_mb = rb_u32(r); m->time_s = rb_u32(r);
        m->prio = rb_u32(r); m->gpus = rb_u32(r);
        m->preemptible = rb_u8(r);
        m->group = rb_u32(r); m->every_s = rb_u32(r);
        STR(r, m->depends);
        break;
    }
    case MSG_C_LOGS: {
        m_logs_t *m = mv;
        m->job_id = rb_u32(r); m->follow = rb_u8(r);
        break;
    }
    case MSG_C_CANCEL_CRON: {
        m_cancel_cron_t *m = mv;
        m->template_id = rb_u32(r);
        break;
    }
    case MSG_S_HELLO_ACK: {
        m_hello_ack_t *m = mv;
        m->ok = rb_u8(r); STR(r, m->message);
        break;
    }
    case MSG_S_REPLY: {
        m_reply_t *m = mv;
        m->req_type = rb_u16(r); m->status = rb_u8(r); m->value = rb_u32(r);
        rb_blob(r, &m->text, &m->text_len);
        break;
    }
    case MSG_S_EVENT: {
        m_event_t *m = mv;
        STR(r, m->text);
        break;
    }
    case MSG_S_LOG_DATA: {
        m_log_data_t *m = mv;
        m->job_id = rb_u32(r); rb_blob(r, &m->data, &m->len);
        break;
    }
    case MSG_S_LOG_END: {
        m_log_end_t *m = mv;
        m->job_id = rb_u32(r); STR(r, m->footer);
        break;
    }
    default:
        return -1;
    }
    return rb_finished(r);   /* error flag set, or bytes left over => malformed */
}

int msg_queue(conn_t *c, uint16_t type, const void *m)
{
    wbuf_t w;
    wb_init(&w);
    int rc = msg_encode(type, m, &w);
    if (rc == 0)
        rc = conn_send(c, type, w.buf, (uint32_t)w.len);
    wb_free(&w);
    return rc;
}

int msg_send_blocking(int fd, uint16_t type, const void *m)
{
    wbuf_t w;
    wb_init(&w);
    int rc = msg_encode(type, m, &w);
    if (rc == 0)
        rc = frame_write_all(fd, type, w.buf, (uint32_t)w.len);
    wb_free(&w);
    return rc;
}

const char *msg_type_name(uint16_t type)
{
    switch (type) {
    case MSG_W_REGISTER:     return "W_REGISTER";
    case MSG_W_HEARTBEAT:    return "W_HEARTBEAT";
    case MSG_W_CACHE_INV:    return "W_CACHE_INV";
    case MSG_W_JOB_STARTED:  return "W_JOB_STARTED";
    case MSG_W_JOB_OUTPUT:   return "W_JOB_OUTPUT";
    case MSG_W_JOB_DONE:     return "W_JOB_DONE";
    case MSG_W_CHECKPOINT:   return "W_CHECKPOINT";
    case MSG_W_CACHE_MISS:   return "W_CACHE_MISS";
    case MSG_W_DRAIN:        return "W_DRAIN";
    case MSG_W_BYE:          return "W_BYE";
    case MSG_S_REGISTER_ACK: return "S_REGISTER_ACK";
    case MSG_S_BIN_BEGIN:    return "S_BIN_BEGIN";
    case MSG_S_BIN_CHUNK:    return "S_BIN_CHUNK";
    case MSG_S_BIN_END:      return "S_BIN_END";
    case MSG_S_CKPT_PUT:     return "S_CKPT_PUT";
    case MSG_S_START_JOB:    return "S_START_JOB";
    case MSG_S_KILL_JOB:     return "S_KILL_JOB";
    case MSG_C_HELLO:        return "C_HELLO";
    case MSG_C_NODES:        return "C_NODES";
    case MSG_C_STATUS:       return "C_STATUS";
    case MSG_C_SUBMIT:       return "C_SUBMIT";
    case MSG_C_LOGS:         return "C_LOGS";
    case MSG_C_LOGS_STOP:    return "C_LOGS_STOP";
    case MSG_C_CANCEL:       return "C_CANCEL";
    case MSG_C_MIGRATE:      return "C_MIGRATE";
    case MSG_C_CRONS:        return "C_CRONS";
    case MSG_C_CANCEL_CRON:  return "C_CANCEL_CRON";
    case MSG_S_HELLO_ACK:    return "S_HELLO_ACK";
    case MSG_S_REPLY:        return "S_REPLY";
    case MSG_S_EVENT:        return "S_EVENT";
    case MSG_S_LOG_DATA:     return "S_LOG_DATA";
    case MSG_S_LOG_END:      return "S_LOG_END";
    }
    return "UNKNOWN";
}

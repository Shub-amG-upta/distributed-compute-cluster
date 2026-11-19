/* Encodes one realistic sample of EVERY message type, decodes it back and compares
 * every field, then writes each framed message to tests/golden/<TYPE>.bin.
 * tests/fakes/test_osnwire.py later decodes + re-encodes those files with Python
 * and checks the bytes are identical: that proves the C and Python codecs agree. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "check.h"
#include "msg.h"

static const char *H1 = "8628b0c1d2e3f405162738495a6b7c8d9eafb0c1d2e3f405162738495a6b7c8d";
static const char *H2 = "0000000000000000000000000000000000000000000000000000000000000001";

static void write_golden(uint16_t type, const wbuf_t *payload)
{
    char path[256];
    snprintf(path, sizeof path, "tests/golden/%s.bin", msg_type_name(type));
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    uint8_t h[FRAME_HDR_BYTES];
    uint32_t len = (uint32_t)payload->len;
    h[0] = (uint8_t)(len >> 24); h[1] = (uint8_t)(len >> 16); h[2] = (uint8_t)(len >> 8); h[3] = (uint8_t)len;
    h[4] = (uint8_t)(type >> 8); h[5] = (uint8_t)type; h[6] = 0; h[7] = PROTO_VERSION;
    fwrite(h, 1, sizeof h, f);
    fwrite(payload->buf, 1, payload->len, f);
    fclose(f);
}

/* encode -> decode into `out`; returns the decode rc and writes the golden file */
static int roundtrip(uint16_t type, const void *in, void *out)
{
    /* Intentionally never freed: decoded blob fields point INTO this buffer (zero-copy),
     * and the caller compares them after we return. A small leak in a test is fine. */
    wbuf_t *w = malloc(sizeof *w);
    wb_init(w);
    CHECK_EQ_INT(msg_encode(type, in, w), 0);
    write_golden(type, w);
    /* a truncated payload must be rejected */
    if (w->len > 0 && out != NULL)
        CHECK_EQ_INT(msg_decode(type, w->buf, (uint32_t)w->len - 1, out), -1);
    return msg_decode(type, w->buf, (uint32_t)w->len, out);
}

int main(void)
{
    mkdir("tests/golden", 0755);

    { m_register_t a = { 4, 2048, 1, "laptop-legz" }, b;
      CHECK_EQ_INT(roundtrip(MSG_W_REGISTER, &a, &b), 0);
      CHECK(b.cores == 4 && b.ram_mb == 2048 && b.gpus == 1);
      CHECK_EQ_STR(b.hostname, "laptop-legz"); }

    { static m_heartbeat_t a, b;
      a.cpu_load = 61; a.njobs = 2; a.ntel = 2;
      a.tel[0].job_id = 7; a.tel[0].t = (telemetry_t){ 46080, 51200, 142, 3, 2100 };
      a.tel[1].job_id = 9; a.tel[1].t = (telemetry_t){ 1024, 1024, 10, 0, 5 };
      CHECK_EQ_INT(roundtrip(MSG_W_HEARTBEAT, &a, &b), 0);
      CHECK(b.cpu_load == 61 && b.njobs == 2 && b.ntel == 2);
      CHECK(b.tel[0].job_id == 7 && b.tel[0].t.rss_kb == 46080 && b.tel[0].t.peak_rss_kb == 51200);
      CHECK(b.tel[0].t.minflt == 142 && b.tel[0].t.majflt == 3 && b.tel[0].t.cpu_ms == 2100);
      CHECK(b.tel[1].job_id == 9 && b.tel[1].t.cpu_ms == 5); }

    { static m_cache_inv_t a, b;
      a.n = 2; strcpy(a.hash[0], H1); strcpy(a.hash[1], H2);
      CHECK_EQ_INT(roundtrip(MSG_W_CACHE_INV, &a, &b), 0);
      CHECK_EQ_INT(b.n, 2);
      CHECK_EQ_STR(b.hash[0], H1);
      CHECK_EQ_STR(b.hash[1], H2); }

    { m_job_started_t a = { 12, 43210 }, b;
      CHECK_EQ_INT(roundtrip(MSG_W_JOB_STARTED, &a, &b), 0);
      CHECK(b.job_id == 12 && b.pid == 43210); }

    { m_job_output_t a = { 5, (const uint8_t *)"tick 1\ntick 2\n", 14 }, b;
      CHECK_EQ_INT(roundtrip(MSG_W_JOB_OUTPUT, &a, &b), 0);
      CHECK(b.job_id == 5 && b.len == 14 && memcmp(b.data, "tick 1\ntick 2\n", 14) == 0); }

    { m_job_done_t a = { 11, RESULT_FAILED, END_SIGNALED, -1, 11, 20480, 1500,
                         "Terminated by signal 11 (SIGSEGV - Segmentation Fault)" }, b;
      CHECK_EQ_INT(roundtrip(MSG_W_JOB_DONE, &a, &b), 0);
      CHECK(b.job_id == 11 && b.result == RESULT_FAILED && b.end_reason == END_SIGNALED);
      CHECK(b.exit_code == -1 && b.term_signal == 11 && b.peak_rss_kb == 20480 && b.cpu_ms == 1500);
      CHECK_EQ_STR(b.diagnosis, a.diagnosis); }

    { m_checkpoint_t a = { 1, (const uint8_t *)"5\n", 2 }, b;
      CHECK_EQ_INT(roundtrip(MSG_W_CHECKPOINT, &a, &b), 0);
      CHECK(b.job_id == 1 && b.len == 2 && b.data[0] == '5'); }

    { m_cache_miss_t a = { 4, "" }, b;
      strcpy(a.hash, H1);
      CHECK_EQ_INT(roundtrip(MSG_W_CACHE_MISS, &a, &b), 0);
      CHECK(b.job_id == 4);
      CHECK_EQ_STR(b.hash, H1); }

    CHECK_EQ_INT(roundtrip(MSG_W_DRAIN, NULL, NULL), 0);

    { m_bye_t a = { BYE_DRAINED }, b;
      CHECK_EQ_INT(roundtrip(MSG_W_BYE, &a, &b), 0);
      CHECK_EQ_INT(b.reason, BYE_DRAINED); }

    { m_register_ack_t a = { 1001 }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_REGISTER_ACK, &a, &b), 0);
      CHECK_EQ_INT(b.worker_id, 1001); }

    { m_bin_begin_t a, b;
      strcpy(a.hash, H1); strcpy(a.name, "hello"); a.size = 33560;
      CHECK_EQ_INT(roundtrip(MSG_S_BIN_BEGIN, &a, &b), 0);
      CHECK_EQ_STR(b.hash, H1);
      CHECK_EQ_STR(b.name, "hello");
      CHECK(b.size == 33560); }

    { m_bin_chunk_t a, b;
      strcpy(a.hash, H1); a.data = (const uint8_t *)"\x7f" "ELF"; a.len = 4;
      CHECK_EQ_INT(roundtrip(MSG_S_BIN_CHUNK, &a, &b), 0);
      CHECK(b.len == 4 && memcmp(b.data, "\x7f" "ELF", 4) == 0); }

    { m_bin_end_t a, b;
      strcpy(a.hash, H1);
      CHECK_EQ_INT(roundtrip(MSG_S_BIN_END, &a, &b), 0);
      CHECK_EQ_STR(b.hash, H1); }

    { m_ckpt_put_t a = { 1, 5, (const uint8_t *)"5\n", 2 }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_CKPT_PUT, &a, &b), 0);
      CHECK(b.job_id == 1 && b.seq == 5 && b.len == 2); }

    { m_start_job_t a, b;
      memset(&a, 0, sizeof a);
      a.job_id = 3; a.attempt = 2; strcpy(a.cmd, "hello"); strcpy(a.hash, H1);
      a.cores = 2; a.ram_mb = 1024; a.time_s = 10; a.gpus = 1; a.has_ckpt = 1;
      CHECK_EQ_INT(roundtrip(MSG_S_START_JOB, &a, &b), 0);
      CHECK(b.job_id == 3 && b.attempt == 2 && b.cores == 2 && b.ram_mb == 1024);
      CHECK(b.time_s == 10 && b.gpus == 1 && b.has_ckpt == 1);
      CHECK_EQ_STR(b.cmd, "hello");
      CHECK_EQ_STR(b.hash, H1); }

    { m_kill_job_t a = { 3, KILL_MIGRATE }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_KILL_JOB, &a, &b), 0);
      CHECK(b.job_id == 3 && b.reason == KILL_MIGRATE); }

    { m_hello_t a = { "lordz" }, b;
      CHECK_EQ_INT(roundtrip(MSG_C_HELLO, &a, &b), 0);
      CHECK_EQ_STR(b.username, "lordz"); }

    CHECK_EQ_INT(roundtrip(MSG_C_NODES, NULL, NULL), 0);
    CHECK_EQ_INT(roundtrip(MSG_C_CRONS, NULL, NULL), 0);

    { m_job_ref_t a = { 42 }, b;
      CHECK_EQ_INT(roundtrip(MSG_C_STATUS, &a, &b), 0);
      CHECK_EQ_INT(b.job_id, 42);
      CHECK_EQ_INT(roundtrip(MSG_C_CANCEL, &a, &b), 0);
      CHECK_EQ_INT(roundtrip(MSG_C_MIGRATE, &a, &b), 0);
      CHECK_EQ_INT(roundtrip(MSG_C_LOGS_STOP, &a, &b), 0);
      CHECK_EQ_INT(b.job_id, 42); }

    { m_submit_t a, b;
      memset(&a, 0, sizeof a);
      strcpy(a.path, "/home/lordz/osn/tests/bin/matrix_multiply");
      a.cores = 2; a.ram_mb = 1024; a.time_s = 10; a.prio = 1; a.gpus = 0;
      a.preemptible = 1; a.group = 3; a.every_s = 0; strcpy(a.depends, "1,2,g3");
      CHECK_EQ_INT(roundtrip(MSG_C_SUBMIT, &a, &b), 0);
      CHECK_EQ_STR(b.path, a.path);
      CHECK(b.cores == 2 && b.ram_mb == 1024 && b.time_s == 10 && b.prio == 1);
      CHECK(b.preemptible == 1 && b.group == 3 && b.every_s == 0);
      CHECK_EQ_STR(b.depends, "1,2,g3"); }

    { m_logs_t a = { 4, 1 }, b;
      CHECK_EQ_INT(roundtrip(MSG_C_LOGS, &a, &b), 0);
      CHECK(b.job_id == 4 && b.follow == 1); }

    { m_cancel_cron_t a = { 2 }, b;
      CHECK_EQ_INT(roundtrip(MSG_C_CANCEL_CRON, &a, &b), 0);
      CHECK_EQ_INT(b.template_id, 2); }

    { m_hello_ack_t a = { 1, "Logged in as lordz." }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_HELLO_ACK, &a, &b), 0);
      CHECK_EQ_INT(b.ok, 1);
      CHECK_EQ_STR(b.message, "Logged in as lordz."); }

    { const char *txt = "[Client] Job submitted.\n[Client] Job ID assigned: 1\n";
      m_reply_t a = { MSG_C_SUBMIT, REPLY_OK, 1, (const uint8_t *)txt, (uint32_t)strlen(txt) }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_REPLY, &a, &b), 0);
      CHECK(b.req_type == MSG_C_SUBMIT && b.status == REPLY_OK && b.value == 1);
      CHECK(b.text_len == strlen(txt) && memcmp(b.text, txt, b.text_len) == 0); }

    { m_event_t a = { "Job 2 RUNNING on Worker 1001." }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_EVENT, &a, &b), 0);
      CHECK_EQ_STR(b.text, a.text); }

    { m_log_data_t a = { 5, (const uint8_t *)"Hello from job\n", 15 }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_LOG_DATA, &a, &b), 0);
      CHECK(b.job_id == 5 && b.len == 15); }

    { m_log_end_t a = { 5, "-- Job 5 finished --" }, b;
      CHECK_EQ_INT(roundtrip(MSG_S_LOG_END, &a, &b), 0);
      CHECK_EQ_STR(b.footer, "-- Job 5 finished --"); }

    /* malformed inputs */
    { wbuf_t w; wb_init(&w);
      wb_u32(&w, 1); wb_i32(&w, 2); wb_u8(&w, 99);              /* one byte too many */
      m_job_started_t s;
      CHECK_EQ_INT(msg_decode(MSG_W_JOB_STARTED, w.buf, (uint32_t)w.len, &s), -1);
      wb_reset(&w);
      wb_u32(&w, 1); wb_u32(&w, 1); wb_u16(&w, MAX_JOBS_PER_WORKER + 1);  /* array too big */
      static m_heartbeat_t hb;
      CHECK_EQ_INT(msg_decode(MSG_W_HEARTBEAT, w.buf, (uint32_t)w.len, &hb), -1);
      CHECK_EQ_INT(msg_decode(0x7777, w.buf, (uint32_t)w.len, &hb), -1); /* unknown type */
      wb_free(&w); }

    CHECK_EQ_STR(msg_type_name(MSG_S_START_JOB), "S_START_JOB");
    CHECK_EQ_STR(msg_type_name(0x7777), "UNKNOWN");

    return CHECK_SUMMARY();
}

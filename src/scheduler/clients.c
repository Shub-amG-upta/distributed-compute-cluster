/*
 * clients.c — client sessions (Track A). A2 version: MINIMAL.
 *
 * A session is attached to a connection, not to a person: two connections may
 * log in with the same username (decision 9), and events for that user go to
 * every one of them. A3 rewrites this file with username validation and every
 * command handler; for now C_HELLO logs in and every other request gets
 * "[Client] Not implemented yet."
 */
#include "clients.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "msg.h"
#include "protocol.h"
#include "sched_api.h"
#include "server.h"
#include "util.h"

typedef struct {
    bool used;
    int  conn_id;
    bool logged_in;
    char username[USERNAME_MAX];
} session_t;

/* One session per client connection, so the connection table size is enough. */
static session_t g_sess[SERVER_MAX_CONNS];

static session_t *session_find(int conn_id)
{
    for (int i = 0; i < SERVER_MAX_CONNS; i++)
        if (g_sess[i].used && g_sess[i].conn_id == conn_id)
            return &g_sess[i];
    return NULL;
}

static session_t *session_get(int conn_id)
{
    session_t *s = session_find(conn_id);
    if (s)
        return s;
    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        if (!g_sess[i].used) {
            memset(&g_sess[i], 0, sizeof g_sess[i]);
            g_sess[i].used = true;
            g_sess[i].conn_id = conn_id;
            return &g_sess[i];
        }
    }
    return NULL;   /* cannot happen: at most SERVER_MAX_CONNS connections exist */
}

static void reply(int conn_id, uint16_t req_type, uint8_t status, uint32_t value, const char *text)
{
    m_reply_t r = { .req_type = req_type, .status = status, .value = value,
                    .text = (const uint8_t *)text, .text_len = (uint32_t)strlen(text) };
    server_send(conn_id, MSG_S_REPLY, &r);
}

static void handle_hello(session_t *s, const uint8_t *p, uint32_t len)
{
    m_hello_t h;
    if (msg_decode(MSG_C_HELLO, p, len, &h) < 0) {
        server_protocol_error(s->conn_id, "bad C_HELLO payload");
        return;
    }
    /* A2: no validation yet (A3 adds it). A HELLO after login replaces the name. */
    strlcpy_osn(s->username, h.username, sizeof s->username);
    s->logged_in = true;

    m_hello_ack_t ack;
    memset(&ack, 0, sizeof ack);
    ack.ok = 1;
    snprintf(ack.message, sizeof ack.message, "Logged in as %s.", s->username);
    server_send(s->conn_id, MSG_S_HELLO_ACK, &ack);
    log_line("Client '%s' logged in from %s", s->username, server_peer(s->conn_id));
}

void clients_on_frame(int conn_id, uint16_t type, const uint8_t *p, uint32_t len)
{
    session_t *s = session_get(conn_id);
    if (!s) {
        server_close(conn_id);
        return;
    }
    switch (type) {
    case MSG_C_HELLO:
        handle_hello(s, p, len);
        return;
    case MSG_C_NODES:
    case MSG_C_STATUS:
    case MSG_C_SUBMIT:
    case MSG_C_LOGS:
    case MSG_C_LOGS_STOP:
    case MSG_C_CANCEL:
    case MSG_C_MIGRATE:
    case MSG_C_CRONS:
    case MSG_C_CANCEL_CRON:
        reply(conn_id, type, REPLY_ERR, 0, "[Client] Not implemented yet.\n");
        return;
    default: {
        char why[64];
        snprintf(why, sizeof why, "unexpected %s from a client", msg_type_name(type));
        server_protocol_error(conn_id, why);
        return;
    }
    }
}

void clients_on_close(int conn_id)
{
    session_t *s = session_find(conn_id);
    if (!s)
        return;
    if (s->logged_in)
        log_line("Client '%s' disconnected.", s->username);
    memset(s, 0, sizeof *s);
}

/* Part 2 of sched_api.h: "[Event] <text>" to EVERY session logged in as user. */
void out_event(const char *user, const char *fmt, ...)
{
    if (!user)
        return;
    m_event_t ev;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.text, sizeof ev.text, fmt, ap);   /* format once, send to all */
    va_end(ap);

    for (int i = 0; i < SERVER_MAX_CONNS; i++) {
        session_t *s = &g_sess[i];
        if (s->used && s->logged_in && strcmp(s->username, user) == 0)
            server_send(s->conn_id, MSG_S_EVENT, &ev);
    }
}

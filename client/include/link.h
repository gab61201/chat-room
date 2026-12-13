#ifndef CHAT_CLIENT_LINK_H
#define CHAT_CLIENT_LINK_H

#include "conn.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* Post-login receiver thread and request hand-off (docs/client_link.md).
 * After cli_link_start only the receiver thread reads the socket; other
 * threads send requests through the link and wait for their response. */

#define CLI_IDLE_TIMEOUT_MS 75000

typedef struct {
    /* OP_MSG_PUSH and seq-0 OP_ERROR_RESP. Runs on the receiver thread:
     * return quickly; never call cli_link_request / cli_link_stop. */
    void (*on_push)(void *ctx, uint16_t opcode,
                    const uint8_t *payload, uint32_t len);
    /* Unrequested disconnect, called once with a CliError reason.
     * Runs on the receiver thread; same restrictions as on_push. */
    void (*on_disconnect)(void *ctx, int reason);
    void *ctx;
} CliLinkHandlers;

typedef struct {
    CliConn *conn;
    CliLinkHandlers h;
    int idle_timeout_ms;
    pthread_t thread;
    int started;

    pthread_mutex_t mu;      /* guards everything below */
    pthread_cond_t cv;       /* signalled on response or disconnect */
    pthread_mutex_t req_mu;  /* one request in flight at a time */
    pthread_mutex_t send_mu; /* one writer at a time */

    int dead;   /* 0 while alive, else the CliError reason */
    int stopping;

    /* the request currently waiting for its response */
    int has_pending;
    uint16_t p_seq;
    uint16_t p_resp_op;
    uint8_t *p_buf;
    size_t p_cap;
    uint32_t p_len;
    int p_done;
    int p_result;
} CliLink;

/* Takes over c (use it only through the link from now on) and starts the
 * receiver thread. idle_timeout_ms <= 0 means CLI_IDLE_TIMEOUT_MS. */
int cli_link_start(CliLink *l, CliConn *c, const CliLinkHandlers *h,
                   int idle_timeout_ms);

/* Wakes and joins the receiver, failing any waiting request with
 * CLI_ERR_CLOSED. Does not call on_disconnect and does not close the fd
 * (the CliConn still owns it). Safe to call twice. */
void cli_link_stop(CliLink *l);

/* Same contract as cli_request, but the response is delivered by the
 * receiver thread; the deadline is the CliConn's timeout_ms. A timeout
 * leaves the link usable. */
int cli_link_request(CliLink *l,
                     uint16_t req_op, const void *req, uint32_t req_len,
                     uint16_t resp_op,
                     uint8_t *resp, size_t resp_cap, uint32_t *resp_len);

/* Sends one packet with a fresh seq without waiting for a response. */
int cli_link_send(CliLink *l, uint16_t op, const void *payload, uint32_t len);

#endif /* CHAT_CLIENT_LINK_H */

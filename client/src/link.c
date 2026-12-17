#define _POSIX_C_SOURCE 200809L

#include "link.h"

#include "conn_internal.h"
#include "net.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

/* Locking: mu guards the link state (dead, stopping, pending, the
 * CliConn's seq and last_err_*); send_mu serializes writes; req_mu
 * serializes requests. Order when nested: req_mu -> mu; send_mu is
 * never held together with mu. */

/* --- receiver thread --- */

/* Delivers a packet addressed to the waiting request (caller holds mu). */
static void deliver(CliLink *l, const PacketHeader *h,
                    const uint8_t *buf, uint32_t n) {
    if (h->opcode == OP_ERROR_RESP) {
        cli_record_server_error(l->conn, buf, n);
        l->p_result = CLI_ERR_SERVER;
    } else if (h->opcode != l->p_resp_op || n > l->p_cap) {
        l->p_result = CLI_ERR_PROTO;
    } else {
        if (n > 0) {
            memcpy(l->p_buf, buf, n);
        }
        l->p_len = n;
        l->p_result = CLI_OK;
    }
    l->p_done = 1;
    pthread_cond_broadcast(&l->cv);
}

/* Handles one packet. Returns CLI_OK, or a CliError that ends the link. */
static int handle_packet(CliLink *l, const PacketHeader *h,
                         const uint8_t *buf, uint32_t n) {
    if (h->opcode == OP_PING) {
        pthread_mutex_lock(&l->send_mu);
        int rc = net_send_packet(l->conn->fd, OP_PONG, 0, NULL, 0);
        pthread_mutex_unlock(&l->send_mu);
        return rc < 0 ? cli_map_net_error(rc) : CLI_OK;
    }

    /* Responses: own seq, or a seq-0 error while a request waits. */
    int to_push = h->opcode == OP_MSG_PUSH ||
                  (h->opcode == OP_ERROR_RESP && h->seq == 0);
    pthread_mutex_lock(&l->mu);
    if (l->has_pending && !l->p_done &&
        (h->seq == l->p_seq || (h->opcode == OP_ERROR_RESP && h->seq == 0))) {
        deliver(l, h, buf, n);
    }
    pthread_mutex_unlock(&l->mu);

    /* Callbacks run without any lock held. Anything else is a stale
     * response and is dropped. */
    if (to_push && l->h.on_push != NULL) {
        l->h.on_push(l->h.ctx, h->opcode, buf, n);
    }
    return CLI_OK;
}

static void *rx_main(void *arg) {
    CliLink *l = arg;
    /* Whole packets are always read, so the stream stays aligned even
     * when a packet is dropped or a request has given up waiting. */
    uint8_t buf[PROTO_MAX_PAYLOAD]; /* 64 KiB on the thread stack */
    int reason;
    for (;;) {
        PacketHeader h;
        int n = net_recv_packet(l->conn->fd, &h, buf, sizeof buf);
        if (n < 0) {
            reason = cli_map_net_error(n);
            break;
        }
        reason = handle_packet(l, &h, buf, (uint32_t)n);
        if (reason != CLI_OK) {
            break;
        }
    }

    pthread_mutex_lock(&l->mu);
    int stopping = l->stopping;
    l->dead = stopping ? CLI_ERR_CLOSED : reason;
    pthread_cond_broadcast(&l->cv);
    pthread_mutex_unlock(&l->mu);

    if (!stopping && l->h.on_disconnect != NULL) {
        l->h.on_disconnect(l->h.ctx, reason);
    }
    return NULL;
}

/* --- lifecycle --- */

int cli_link_start(CliLink *l, CliConn *c, const CliLinkHandlers *h,
                   int idle_timeout_ms) {
    if (l == NULL || c == NULL || c->fd < 0) {
        return CLI_ERR_INVALID_ARG;
    }
    memset(l, 0, sizeof *l);
    l->conn = c;
    if (h != NULL) {
        l->h = *h;
    }
    l->idle_timeout_ms =
        idle_timeout_ms > 0 ? idle_timeout_ms : CLI_IDLE_TIMEOUT_MS;

    pthread_mutex_init(&l->mu, NULL);
    pthread_mutex_init(&l->req_mu, NULL);
    pthread_mutex_init(&l->send_mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&l->cv, &ca);
    pthread_condattr_destroy(&ca);

    /* Idle detection: any byte resets SO_RCVTIMEO (server pings every
     * 30 s). Clear the send timeout so a write never inherits it. */
    if (net_set_timeout(c->fd, l->idle_timeout_ms, 0) != NET_OK) {
        return CLI_ERR_IO;
    }
    if (pthread_create(&l->thread, NULL, rx_main, l) != 0) {
        return CLI_ERR_IO;
    }
    l->started = 1;
    return CLI_OK;
}

void cli_link_stop(CliLink *l) {
    if (l == NULL || !l->started) {
        return;
    }
    pthread_mutex_lock(&l->mu);
    l->stopping = 1;
    pthread_mutex_unlock(&l->mu);

    /* Wakes the blocked recv with EOF; the fd itself stays open. */
    shutdown(l->conn->fd, SHUT_RDWR);
    pthread_join(l->thread, NULL);
    l->started = 0;
    /* Mutexes are not destroyed: a request thread may still be on its
     * way out. Later calls see dead = CLI_ERR_CLOSED. */
}

/* --- requests --- */

static int send_locked(CliLink *l, uint16_t op, uint16_t seq,
                       const void *payload, uint32_t len) {
    pthread_mutex_lock(&l->send_mu);
    int rc = net_send_packet(l->conn->fd, op, seq, payload, len);
    pthread_mutex_unlock(&l->send_mu);
    return rc < 0 ? cli_map_net_error(rc) : CLI_OK;
}

static struct timespec deadline_after(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

int cli_link_request(CliLink *l,
                     uint16_t req_op, const void *req, uint32_t req_len,
                     uint16_t resp_op,
                     uint8_t *resp, size_t resp_cap, uint32_t *resp_len) {
    if (l == NULL || l->conn == NULL || resp_len == NULL ||
        (req == NULL && req_len > 0) || (resp == NULL && resp_cap > 0)) {
        return CLI_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&l->req_mu);
    pthread_mutex_lock(&l->mu);
    if (l->dead) {
        int dead = l->dead;
        pthread_mutex_unlock(&l->mu);
        pthread_mutex_unlock(&l->req_mu);
        return dead;
    }
    uint16_t seq = cli_take_seq(l->conn);
    l->has_pending = 1;
    l->p_seq = seq;
    l->p_resp_op = resp_op;
    l->p_buf = resp;
    l->p_cap = resp_cap;
    l->p_len = 0;
    l->p_done = 0;
    l->p_result = CLI_ERR_TIMEOUT;
    pthread_mutex_unlock(&l->mu);

    int rc = send_locked(l, req_op, seq, req, req_len);

    pthread_mutex_lock(&l->mu);
    if (rc == CLI_OK) {
        struct timespec dl = deadline_after(l->conn->timeout_ms);
        while (!l->p_done && !l->dead) {
            if (pthread_cond_timedwait(&l->cv, &l->mu, &dl) == ETIMEDOUT) {
                break;
            }
        }
        if (l->p_done) {
            rc = l->p_result;
            if (rc == CLI_OK) {
                *resp_len = l->p_len;
            }
        } else {
            rc = l->dead ? l->dead : CLI_ERR_TIMEOUT;
        }
    }
    /* From here on the receiver no longer touches resp. */
    l->has_pending = 0;
    pthread_mutex_unlock(&l->mu);
    pthread_mutex_unlock(&l->req_mu);
    return rc;
}

int cli_link_send(CliLink *l, uint16_t op, const void *payload, uint32_t len) {
    if (l == NULL || l->conn == NULL || (payload == NULL && len > 0)) {
        return CLI_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&l->mu);
    if (l->dead) {
        int dead = l->dead;
        pthread_mutex_unlock(&l->mu);
        return dead;
    }
    uint16_t seq = cli_take_seq(l->conn);
    pthread_mutex_unlock(&l->mu);
    return send_locked(l, op, seq, payload, len);
}

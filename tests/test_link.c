#define _POSIX_C_SOURCE 200809L

#include "link.h"
#include "net.h"

#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* The test's main thread plays the server on the peer end of a
 * socketpair; the link runs its own receiver thread. Requests block, so
 * they run on a helper thread (AsyncReq) while the main thread reads the
 * request and answers it. Responses cannot be queued in advance: the
 * receiver would read them before the request is registered and drop
 * them as stale. */

#define REQ_TIMEOUT_MS 300

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ---------------- handler recorder ---------------- */

typedef struct {
    pthread_mutex_t mu;
    int push_count;
    uint16_t push_op;
    uint8_t push_payload[64];
    uint32_t push_len;
    int disc_count;
    int disc_reason;
} Recorder;

static void on_push(void *ctx, uint16_t op, const uint8_t *p, uint32_t len) {
    Recorder *r = ctx;
    pthread_mutex_lock(&r->mu);
    r->push_count++;
    r->push_op = op;
    r->push_len = len;
    if (len <= sizeof r->push_payload) {
        memcpy(r->push_payload, p, len);
    }
    pthread_mutex_unlock(&r->mu);
}

static void on_disconnect(void *ctx, int reason) {
    Recorder *r = ctx;
    pthread_mutex_lock(&r->mu);
    r->disc_count++;
    r->disc_reason = reason;
    pthread_mutex_unlock(&r->mu);
}

static int rec_get(Recorder *r, const int *field) {
    pthread_mutex_lock(&r->mu);
    int v = *field;
    pthread_mutex_unlock(&r->mu);
    return v;
}

/* Polls until *field >= want (up to ~2 s). */
static int rec_wait(Recorder *r, const int *field, int want) {
    for (int i = 0; i < 200; ++i) {
        if (rec_get(r, field) >= want) {
            return 1;
        }
        nap_ms(10);
    }
    return 0;
}

/* ---------------- fixture ---------------- */

typedef struct {
    CliConn c;
    CliLink l;
    Recorder rec;
    int srv;
} Fixture;

static void fx_start(Fixture *f, uint16_t first_seq, int idle_ms) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    cli_conn_init_fd(&f->c, fds[0], REQ_TIMEOUT_MS);
    f->c.next_seq = first_seq;
    f->srv = fds[1];
    assert(net_set_timeout(f->srv, 2000, 2000) == 0);

    memset(&f->rec, 0, sizeof f->rec);
    pthread_mutex_init(&f->rec.mu, NULL);
    CliLinkHandlers h = {on_push, on_disconnect, &f->rec};
    assert(cli_link_start(&f->l, &f->c, &h, idle_ms) == CLI_OK);
}

static void fx_end(Fixture *f) {
    cli_link_stop(&f->l);
    cli_close(&f->c);
    if (f->srv >= 0) {
        close(f->srv);
    }
    pthread_mutex_destroy(&f->rec.mu);
}

static int srv_recv(Fixture *f, PacketHeader *h, uint8_t *buf, size_t cap) {
    int n = net_recv_packet(f->srv, h, buf, cap);
    assert(n >= 0);
    return n;
}

static void srv_send(Fixture *f, uint16_t op, uint16_t seq,
                     const void *p, uint32_t len) {
    assert(net_send_packet(f->srv, op, seq, p, len) == 0);
}

/* ---------------- async request ---------------- */

typedef struct {
    CliLink *l;
    uint16_t req_op;
    uint8_t req[16];
    uint32_t req_len;
    uint16_t resp_op;
    size_t resp_cap;
    uint8_t resp[64];
    uint32_t resp_len;
    int rc;
    pthread_t t;
} AsyncReq;

static void *async_main(void *arg) {
    AsyncReq *a = arg;
    a->rc = cli_link_request(a->l, a->req_op, a->req, a->req_len,
                             a->resp_op, a->resp, a->resp_cap, &a->resp_len);
    return NULL;
}

static void async_start_cap(AsyncReq *a, CliLink *l, uint16_t req_op,
                            const char *payload, uint16_t resp_op,
                            size_t resp_cap) {
    memset(a, 0, sizeof *a);
    a->l = l;
    a->req_op = req_op;
    a->req_len = (uint32_t)strlen(payload);
    memcpy(a->req, payload, a->req_len);
    a->resp_op = resp_op;
    a->resp_cap = resp_cap;
    a->rc = 12345;
    assert(pthread_create(&a->t, NULL, async_main, a) == 0);
}

static void async_start(AsyncReq *a, CliLink *l, uint16_t req_op,
                        const char *payload, uint16_t resp_op) {
    async_start_cap(a, l, req_op, payload, resp_op, sizeof a->resp);
}

static int async_join(AsyncReq *a) {
    pthread_join(a->t, NULL);
    return a->rc;
}

/* ---------------- tests ---------------- */

static void test_request_roundtrip(void) {
    Fixture f;
    fx_start(&f, 5, 0); /* seq continues from the CliConn */

    AsyncReq a;
    async_start(&a, &f.l, OP_ROOM_LIST_REQ, "kw", OP_ROOM_LIST_RESP);
    PacketHeader h;
    uint8_t buf[64];
    assert(srv_recv(&f, &h, buf, sizeof buf) == 2);
    assert(h.opcode == OP_ROOM_LIST_REQ && h.seq == 5);
    assert(memcmp(buf, "kw", 2) == 0);

    const uint8_t r[3] = {0x00, 0x00, 0x07};
    srv_send(&f, OP_ROOM_LIST_RESP, 5, r, sizeof r);
    assert(async_join(&a) == CLI_OK);
    assert(a.resp_len == 3 && memcmp(a.resp, r, 3) == 0);

    fx_end(&f);
}

static void test_idle_ping_answered(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    srv_send(&f, OP_PING, 0, NULL, 0);
    PacketHeader h;
    uint8_t buf[16];
    assert(srv_recv(&f, &h, buf, sizeof buf) == 0);
    assert(h.opcode == OP_PONG && h.seq == 0);

    fx_end(&f);
}

static void test_push_delivered(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    const uint8_t p[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    srv_send(&f, OP_MSG_PUSH, 0, p, sizeof p);
    assert(rec_wait(&f.rec, &f.rec.push_count, 1));
    pthread_mutex_lock(&f.rec.mu);
    assert(f.rec.push_op == OP_MSG_PUSH);
    assert(f.rec.push_len == 4 && memcmp(f.rec.push_payload, p, 4) == 0);
    pthread_mutex_unlock(&f.rec.mu);

    /* seq-0 error with no request waiting also goes to on_push */
    const uint8_t e[] = {0x00, 0x04, 0x00, 0x01, 'x'};
    srv_send(&f, OP_ERROR_RESP, 0, e, sizeof e);
    assert(rec_wait(&f.rec, &f.rec.push_count, 2));
    pthread_mutex_lock(&f.rec.mu);
    assert(f.rec.push_op == OP_ERROR_RESP);
    pthread_mutex_unlock(&f.rec.mu);
    assert(rec_get(&f.rec, &f.rec.disc_count) == 0);

    fx_end(&f);
}

static void test_error_resp_for_request(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    AsyncReq a;
    async_start(&a, &f.l, OP_ROOM_LIST_REQ, "", OP_ROOM_LIST_RESP);
    PacketHeader h;
    uint8_t buf[16];
    srv_recv(&f, &h, buf, sizeof buf);
    const uint8_t e[] = {0x00, 0x02, 0x00, 0x0E, 'l', 'o', 'g', 'i', 'n', ' ',
                         'r', 'e', 'q', 'u', 'i', 'r', 'e', 'd'};
    srv_send(&f, OP_ERROR_RESP, h.seq, e, sizeof e);
    assert(async_join(&a) == CLI_ERR_SERVER);
    assert(f.c.last_err_code == 2);
    assert(strcmp(f.c.last_err_msg, "login required") == 0);

    fx_end(&f);
}

static void test_timeout_keeps_link_usable(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    AsyncReq a;
    async_start(&a, &f.l, OP_HISTORY_REQ, "a", OP_HISTORY_RESP);
    PacketHeader h;
    uint8_t buf[16];
    srv_recv(&f, &h, buf, sizeof buf);
    uint16_t late_seq = h.seq;
    assert(async_join(&a) == CLI_ERR_TIMEOUT); /* nobody answered */

    /* late response for the abandoned request is dropped */
    const uint8_t stale[1] = {0xEE};
    srv_send(&f, OP_HISTORY_RESP, late_seq, stale, 1);

    async_start(&a, &f.l, OP_HISTORY_REQ, "b", OP_HISTORY_RESP);
    srv_recv(&f, &h, buf, sizeof buf);
    assert(h.seq == (uint16_t)(late_seq + 1));
    const uint8_t good[1] = {0x42};
    srv_send(&f, OP_HISTORY_RESP, h.seq, good, 1);
    assert(async_join(&a) == CLI_OK);
    assert(a.resp_len == 1 && a.resp[0] == 0x42);
    assert(rec_get(&f.rec, &f.rec.disc_count) == 0);

    fx_end(&f);
}

static void test_proto_errors(void) {
    Fixture f;
    fx_start(&f, 1, 0);
    PacketHeader h;
    uint8_t buf[16];

    /* response larger than resp_cap */
    AsyncReq a;
    async_start_cap(&a, &f.l, OP_HISTORY_REQ, "a", OP_HISTORY_RESP, 2);
    srv_recv(&f, &h, buf, sizeof buf);
    const uint8_t big[100] = {0};
    srv_send(&f, OP_HISTORY_RESP, h.seq, big, sizeof big);
    assert(async_join(&a) == CLI_ERR_PROTO);

    /* right seq, wrong opcode */
    async_start(&a, &f.l, OP_HISTORY_REQ, "b", OP_HISTORY_RESP);
    srv_recv(&f, &h, buf, sizeof buf);
    srv_send(&f, OP_ROOM_LIST_RESP, h.seq, NULL, 0);
    assert(async_join(&a) == CLI_ERR_PROTO);

    fx_end(&f);
}

static void test_server_close(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    AsyncReq a;
    async_start(&a, &f.l, OP_HISTORY_REQ, "a", OP_HISTORY_RESP);
    PacketHeader h;
    uint8_t buf[16];
    srv_recv(&f, &h, buf, sizeof buf);
    close(f.srv);
    f.srv = -1;

    assert(async_join(&a) == CLI_ERR_CLOSED);
    assert(rec_wait(&f.rec, &f.rec.disc_count, 1));
    assert(rec_get(&f.rec, &f.rec.disc_reason) == CLI_ERR_CLOSED);

    /* later calls fail at once with the same reason */
    uint8_t resp[8];
    uint32_t rlen;
    assert(cli_link_request(&f.l, OP_HISTORY_REQ, NULL, 0, OP_HISTORY_RESP,
                            resp, sizeof resp, &rlen) == CLI_ERR_CLOSED);
    assert(cli_link_send(&f.l, OP_ROOM_LEAVE, NULL, 0) == CLI_ERR_CLOSED);
    nap_ms(50);
    assert(rec_get(&f.rec, &f.rec.disc_count) == 1); /* exactly once */

    fx_end(&f);
}

static void test_idle_timeout(void) {
    Fixture f;
    fx_start(&f, 1, 200);
    assert(rec_wait(&f.rec, &f.rec.disc_count, 1));
    assert(rec_get(&f.rec, &f.rec.disc_reason) == CLI_ERR_TIMEOUT);
    fx_end(&f);
}

static void test_send_without_response(void) {
    Fixture f;
    fx_start(&f, 9, 0);

    const uint8_t room[4] = {0, 0, 0, 3};
    assert(cli_link_send(&f.l, OP_ROOM_LEAVE, room, 4) == CLI_OK);
    PacketHeader h;
    uint8_t buf[16];
    assert(srv_recv(&f, &h, buf, sizeof buf) == 4);
    assert(h.opcode == OP_ROOM_LEAVE && h.seq == 9);
    assert(memcmp(buf, room, 4) == 0);

    fx_end(&f);
}

static void test_stop(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    AsyncReq a;
    async_start(&a, &f.l, OP_HISTORY_REQ, "a", OP_HISTORY_RESP);
    PacketHeader h;
    uint8_t buf[16];
    srv_recv(&f, &h, buf, sizeof buf); /* request is now waiting */

    cli_link_stop(&f.l);
    assert(async_join(&a) == CLI_ERR_CLOSED);
    assert(rec_get(&f.rec, &f.rec.disc_count) == 0);
    assert(fcntl(f.c.fd, F_GETFD) != -1); /* fd still open */
    cli_link_stop(&f.l);                  /* second stop is harmless */

    fx_end(&f);
}

static void test_concurrent_requests(void) {
    Fixture f;
    fx_start(&f, 1, 0);

    AsyncReq a, b;
    async_start(&a, &f.l, OP_HISTORY_REQ, "A", OP_HISTORY_RESP);
    async_start(&b, &f.l, OP_HISTORY_REQ, "B", OP_HISTORY_RESP);

    /* requests are serialized: answer each by echoing its payload */
    for (int i = 0; i < 2; ++i) {
        PacketHeader h;
        uint8_t buf[16];
        int n = srv_recv(&f, &h, buf, sizeof buf);
        assert(n == 1);
        srv_send(&f, OP_HISTORY_RESP, h.seq, buf, 1);
    }
    assert(async_join(&a) == CLI_OK && a.resp_len == 1 && a.resp[0] == 'A');
    assert(async_join(&b) == CLI_OK && b.resp_len == 1 && b.resp[0] == 'B');

    fx_end(&f);
}

int main(void) {
    test_request_roundtrip();
    test_idle_ping_answered();
    test_push_delivered();
    test_error_resp_for_request();
    test_timeout_keeps_link_usable();
    test_proto_errors();
    test_server_close();
    test_idle_timeout();
    test_send_without_response();
    test_stop();
    test_concurrent_requests();
    printf("test_link: all tests passed\n");
    return 0;
}

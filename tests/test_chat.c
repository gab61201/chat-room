#define _POSIX_C_SOURCE 200809L

#include "chat.h"
#include "net.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Wrappers run over a real CliLink on a socketpair. The fake server is a
 * helper thread that reads one request, records it, and answers with a
 * prepared response (echoing the seq). Expected request bytes are
 * written by hand from docs/packet.md §4.4-4.6. */

/* ---------------- fixture ---------------- */

typedef struct {
    CliConn c;
    CliLink l;
    int srv;
} Fixture;

static void fx_start(Fixture *f) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    cli_conn_init_fd(&f->c, fds[0], 1000);
    f->srv = fds[1];
    assert(net_set_timeout(f->srv, 2000, 2000) == 0);
    assert(cli_link_start(&f->l, &f->c, NULL, 0) == CLI_OK);
}

static void fx_end(Fixture *f) {
    cli_link_stop(&f->l);
    cli_close(&f->c);
    close(f->srv);
}

static void assert_nothing_sent(Fixture *f) {
    uint8_t b;
    assert(recv(f->srv, &b, 1, MSG_DONTWAIT) < 0);
}

/* ---------------- fake server thread ---------------- */

typedef struct {
    int srv;
    uint16_t resp_op;
    uint8_t resp[512];
    uint32_t resp_len;
    /* recorded request */
    int got;
    PacketHeader req;
    uint8_t req_payload[8192];
    uint32_t req_len;
    pthread_t t;
} FakeServer;

static void *fake_main(void *arg) {
    FakeServer *fs = arg;
    int n = net_recv_packet(fs->srv, &fs->req, fs->req_payload,
                            sizeof fs->req_payload);
    if (n < 0) {
        return NULL;
    }
    fs->got = 1;
    fs->req_len = (uint32_t)n;
    net_send_packet(fs->srv, fs->resp_op, fs->req.seq, fs->resp,
                    fs->resp_len);
    return NULL;
}

static void fake_start(FakeServer *fs, Fixture *f, uint16_t resp_op,
                       const uint8_t *resp, uint32_t len) {
    memset(fs, 0, sizeof *fs);
    fs->srv = f->srv;
    fs->resp_op = resp_op;
    memcpy(fs->resp, resp, len);
    fs->resp_len = len;
    assert(pthread_create(&fs->t, NULL, fake_main, fs) == 0);
}

static void fake_join(FakeServer *fs) {
    pthread_join(fs->t, NULL);
}

/* Asserts the recorded request is (op, bytes). */
static void assert_req(const FakeServer *fs, uint16_t op,
                       const uint8_t *bytes, uint32_t len) {
    assert(fs->got);
    assert(fs->req.opcode == op);
    assert(fs->req_len == len);
    assert(memcmp(fs->req_payload, bytes, len) == 0);
}

/* ---------------- room list ---------------- */

static const uint8_t ROOM_LIST_RESP[] = {
    0x00, 0x00,                         /* status OK */
    0x00, 0x00, 0x00, 0x02,             /* room_count 2 */
    0x00, 0x00, 0x00, 0x01,             /* room_id 1 */
    0x00, 0x05, 'l', 'o', 'b', 'b', 'y', /* name */
    0x00, 0x00, 0x00, 0x03,             /* member_count 3 */
    0x00,                               /* public */
    0x00, 0x00, 0x00, 0x07,             /* room_id 7 */
    0x00, 0x03, 'v', 'i', 'p',
    0x00, 0x00, 0x00, 0x01,
    0x01                                /* private */
};

static void test_room_list(void) {
    Fixture f;
    fx_start(&f);
    FakeServer fs;
    CliRoom rooms[4];
    size_t count = 99;

    fake_start(&fs, &f, OP_ROOM_LIST_RESP, ROOM_LIST_RESP,
               sizeof ROOM_LIST_RESP);
    assert(cli_room_list(&f.l, "ab", rooms, 4, &count) == 0);
    fake_join(&fs);
    const uint8_t req[] = {0x00, 0x02, 'a', 'b'};
    assert_req(&fs, OP_ROOM_LIST_REQ, req, sizeof req);
    assert(count == 2);
    assert(rooms[0].room_id == 1 && strcmp(rooms[0].name, "lobby") == 0);
    assert(rooms[0].member_count == 3 && rooms[0].is_private == 0);
    assert(rooms[1].room_id == 7 && strcmp(rooms[1].name, "vip") == 0);
    assert(rooms[1].member_count == 1 && rooms[1].is_private == 1);

    /* cap smaller than the list; NULL keyword = empty string */
    fake_start(&fs, &f, OP_ROOM_LIST_RESP, ROOM_LIST_RESP,
               sizeof ROOM_LIST_RESP);
    assert(cli_room_list(&f.l, NULL, rooms, 1, &count) == 0);
    fake_join(&fs);
    const uint8_t empty_kw[] = {0x00, 0x00};
    assert_req(&fs, OP_ROOM_LIST_REQ, empty_kw, sizeof empty_kw);
    assert(count == 1 && rooms[0].room_id == 1);

    /* truncated: drop the last byte */
    fake_start(&fs, &f, OP_ROOM_LIST_RESP, ROOM_LIST_RESP,
               sizeof ROOM_LIST_RESP - 1);
    assert(cli_room_list(&f.l, "", rooms, 4, &count) == CLI_ERR_PROTO);
    fake_join(&fs);

    fx_end(&f);
}

/* ---------------- create / join / leave ---------------- */

static void test_room_create(void) {
    Fixture f;
    fx_start(&f);
    FakeServer fs;
    uint32_t id = 0;

    const uint8_t ok[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x07};
    fake_start(&fs, &f, OP_ROOM_CREATE_RESP, ok, sizeof ok);
    assert(cli_room_create(&f.l, "vip", 1, "pw", &id) == 0);
    fake_join(&fs);
    const uint8_t req[] = {0x00, 0x03, 'v', 'i', 'p', 0x01,
                           0x00, 0x02, 'p', 'w'};
    assert_req(&fs, OP_ROOM_CREATE_REQ, req, sizeof req);
    assert(id == 7);

    /* public room: empty password field */
    fake_start(&fs, &f, OP_ROOM_CREATE_RESP, ok, sizeof ok);
    assert(cli_room_create(&f.l, "pub", 0, NULL, &id) == 0);
    fake_join(&fs);
    const uint8_t req_pub[] = {0x00, 0x03, 'p', 'u', 'b', 0x00, 0x00, 0x00};
    assert_req(&fs, OP_ROOM_CREATE_REQ, req_pub, sizeof req_pub);

    /* ROOM_NAME_EXISTS: status only, id untouched */
    const uint8_t exists[] = {0x00, 0x04};
    id = 77;
    fake_start(&fs, &f, OP_ROOM_CREATE_RESP, exists, sizeof exists);
    assert(cli_room_create(&f.l, "vip", 1, "pw", &id) == 4);
    fake_join(&fs);
    assert(id == 77);

    fx_end(&f);
}

static void test_room_join_and_leave(void) {
    Fixture f;
    fx_start(&f);
    FakeServer fs;
    uint32_t members = 0;

    const uint8_t ok[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x02};
    fake_start(&fs, &f, OP_ROOM_JOIN_RESP, ok, sizeof ok);
    assert(cli_room_join(&f.l, 7, "pw", &members) == 0);
    fake_join(&fs);
    const uint8_t req[] = {0x00, 0x00, 0x00, 0x07, 0x00, 0x02, 'p', 'w'};
    assert_req(&fs, OP_ROOM_JOIN_REQ, req, sizeof req);
    assert(members == 2);

    const uint8_t wrong[] = {0x00, 0x07}; /* ROOM_PASSWORD_WRONG */
    members = 77;
    fake_start(&fs, &f, OP_ROOM_JOIN_RESP, wrong, sizeof wrong);
    assert(cli_room_join(&f.l, 7, NULL, &members) == 7);
    fake_join(&fs);
    const uint8_t req_nopw[] = {0x00, 0x00, 0x00, 0x07, 0x00, 0x00};
    assert_req(&fs, OP_ROOM_JOIN_REQ, req_nopw, sizeof req_nopw);
    assert(members == 77);

    /* leave: no response */
    assert(cli_room_leave(&f.l, 7) == CLI_OK);
    PacketHeader h;
    uint8_t buf[16];
    assert(net_recv_packet(f.srv, &h, buf, sizeof buf) == 4);
    const uint8_t leave[] = {0x00, 0x00, 0x00, 0x07};
    assert(h.opcode == OP_ROOM_LEAVE && memcmp(buf, leave, 4) == 0);

    fx_end(&f);
}

/* ---------------- messages ---------------- */

static void test_msg_send(void) {
    Fixture f;
    fx_start(&f);
    FakeServer fs;
    uint64_t ts = 0;

    const uint8_t ack[] = {0x00, 0x00,
                           0x00, 0x00, 0x01, 0x8C, 0x00, 0x00, 0x00, 0x2A};
    fake_start(&fs, &f, OP_MSG_ACK, ack, sizeof ack);
    assert(cli_msg_send(&f.l, 7, "hi", &ts) == 0);
    fake_join(&fs);
    const uint8_t req[] = {0x00, 0x00, 0x00, 0x07, 0x00, 0x02, 'h', 'i'};
    assert_req(&fs, OP_MSG_SEND, req, sizeof req);
    assert(ts == 0x0000018C0000002AULL);

    const uint8_t not_member[] = {0x00, 0x08};
    ts = 77;
    fake_start(&fs, &f, OP_MSG_ACK, not_member, sizeof not_member);
    assert(cli_msg_send(&f.l, 7, "hi", &ts) == 8);
    fake_join(&fs);
    assert(ts == 77);

    /* OK but timestamp missing */
    const uint8_t short_ack[] = {0x00, 0x00, 0x00};
    fake_start(&fs, &f, OP_MSG_ACK, short_ack, sizeof short_ack);
    assert(cli_msg_send(&f.l, 7, "hi", &ts) == CLI_ERR_PROTO);
    fake_join(&fs);

    fx_end(&f);
}

static const uint8_t HISTORY_RESP[] = {
    0x00, 0x00,                         /* status */
    0x00, 0x00, 0x00, 0x07,             /* room_id 7 */
    0x00, 0x00, 0x00, 0x02,             /* count 2 */
    0x00, 0x02, 'A', 'l',               /* sender */
    0, 0, 0, 0, 0, 0, 0, 1,             /* ts 1 */
    0x00, 0x01, 'a',                    /* content */
    0x00, 0x02, 'B', 'o',
    0, 0, 0, 0, 0, 0, 0, 2,
    0x00, 0x01, 'b'
};

static void test_history(void) {
    Fixture f;
    fx_start(&f);
    FakeServer fs;
    static CliMessage msgs[4];
    size_t count = 0;

    fake_start(&fs, &f, OP_HISTORY_RESP, HISTORY_RESP, sizeof HISTORY_RESP);
    assert(cli_history(&f.l, 7, 2, msgs, 4, &count) == 0);
    fake_join(&fs);
    const uint8_t req[] = {0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x02};
    assert_req(&fs, OP_HISTORY_REQ, req, sizeof req);
    assert(count == 2);
    assert(msgs[0].room_id == 7 && strcmp(msgs[0].sender, "Al") == 0);
    assert(msgs[0].ts_ms == 1 && strcmp(msgs[0].content, "a") == 0);
    assert(strcmp(msgs[1].sender, "Bo") == 0 && msgs[1].ts_ms == 2);
    assert(strcmp(msgs[1].content, "b") == 0);

    /* cap 1: only the first (oldest) message */
    fake_start(&fs, &f, OP_HISTORY_RESP, HISTORY_RESP, sizeof HISTORY_RESP);
    assert(cli_history(&f.l, 7, 0, msgs, 1, &count) == 0);
    fake_join(&fs);
    assert(count == 1 && strcmp(msgs[0].sender, "Al") == 0);

    /* room_id mismatch */
    uint8_t other[sizeof HISTORY_RESP];
    memcpy(other, HISTORY_RESP, sizeof other);
    other[5] = 0x08;
    fake_start(&fs, &f, OP_HISTORY_RESP, other, sizeof other);
    assert(cli_history(&f.l, 7, 0, msgs, 4, &count) == CLI_ERR_PROTO);
    fake_join(&fs);

    /* truncated */
    fake_start(&fs, &f, OP_HISTORY_RESP, HISTORY_RESP,
               sizeof HISTORY_RESP - 1);
    assert(cli_history(&f.l, 7, 0, msgs, 4, &count) == CLI_ERR_PROTO);
    fake_join(&fs);

    fx_end(&f);
}

/* ---------------- input checks ---------------- */

static void test_input_checks(void) {
    Fixture f;
    fx_start(&f);
    char s65[66], s129[130];
    memset(s65, 'n', 65); s65[65] = '\0';
    memset(s129, 'p', 129); s129[129] = '\0';
    char *s4097 = malloc(4098);
    assert(s4097 != NULL);
    memset(s4097, 'c', 4097); s4097[4097] = '\0';

    CliRoom rooms[2];
    static CliMessage msgs[2];
    size_t count;
    uint32_t u32;
    uint64_t u64;

    assert(cli_room_list(&f.l, s65, rooms, 2, &count) == CLI_ERR_INVALID_ARG);
    assert(cli_room_list(&f.l, "", NULL, 2, &count) == CLI_ERR_INVALID_ARG);
    assert(cli_room_list(&f.l, "", rooms, 2, NULL) == CLI_ERR_INVALID_ARG);
    assert(cli_room_create(&f.l, "", 0, NULL, &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_create(&f.l, s65, 0, NULL, &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_create(&f.l, "r", 1, "", &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_create(&f.l, "r", 1, s129, &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_create(&f.l, "r", 0, "pw", &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_join(&f.l, 0, NULL, &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_join(&f.l, 7, s129, &u32) == CLI_ERR_INVALID_ARG);
    assert(cli_room_leave(&f.l, 0) == CLI_ERR_INVALID_ARG);
    assert(cli_msg_send(&f.l, 7, "", &u64) == CLI_ERR_INVALID_ARG);
    assert(cli_msg_send(&f.l, 7, s4097, &u64) == CLI_ERR_INVALID_ARG);
    assert(cli_msg_send(&f.l, 0, "hi", &u64) == CLI_ERR_INVALID_ARG);
    assert(cli_history(&f.l, 7, 201, msgs, 2, &count) == CLI_ERR_INVALID_ARG);
    assert(cli_history(&f.l, 0, 0, msgs, 2, &count) == CLI_ERR_INVALID_ARG);
    assert_nothing_sent(&f);

    /* boundaries accepted: 4096-byte content reaches the server */
    s4097[4096] = '\0';
    const uint8_t ack[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    FakeServer fs;
    fake_start(&fs, &f, OP_MSG_ACK, ack, sizeof ack);
    assert(cli_msg_send(&f.l, 7, s4097, &u64) == 0);
    fake_join(&fs);
    assert(fs.req_len == 4 + 2 + 4096);

    free(s4097);
    fx_end(&f);
}

/* ---------------- parsing ---------------- */

static void test_parse_push(void) {
    const uint8_t p[] = {
        0x00, 0x00, 0x00, 0x07,
        0x00, 0x02, 'A', 'l',
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x00, 0x03, 'h', 'e', 'y'
    };
    static CliMessage m;
    assert(cli_parse_push(p, sizeof p, &m) == CLI_OK);
    assert(m.room_id == 7 && strcmp(m.sender, "Al") == 0);
    assert(m.ts_ms == 0x0102030405060708ULL);
    assert(strcmp(m.content, "hey") == 0);

    assert(cli_parse_push(p, sizeof p - 1, &m) == CLI_ERR_PROTO);

    /* 65-byte sender exceeds the username limit */
    uint8_t big[4 + 2 + 65 + 8 + 2];
    memset(big, 0, sizeof big);
    big[5] = 65;
    memset(big + 6, 's', 65);
    assert(cli_parse_push(big, sizeof big, &m) == CLI_ERR_PROTO);
    assert(cli_parse_push(NULL, 0, &m) == CLI_ERR_INVALID_ARG);
}

static void test_parse_error(void) {
    const uint8_t e[] = {0x00, 0x02, 0x00, 0x05, 'l', 'o', 'g', 'i', 'n'};
    uint16_t code = 0;
    char msg[32];
    assert(cli_parse_error(e, sizeof e, &code, msg, sizeof msg) == CLI_OK);
    assert(code == 2 && strcmp(msg, "login") == 0);
    assert(cli_parse_error(e, 1, &code, msg, sizeof msg) == CLI_ERR_PROTO);
    assert(cli_parse_error(e, sizeof e, &code, msg, 5) == CLI_ERR_PROTO);
}

int main(void) {
    test_room_list();
    test_room_create();
    test_room_join_and_leave();
    test_msg_send();
    test_history();
    test_input_checks();
    test_parse_push();
    test_parse_error();
    printf("test_chat: all tests passed\n");
    return 0;
}

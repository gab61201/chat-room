#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "dispatch.h"

#include "net.h"
#include "db.h"
#include "shm.h"
#include "session.h"
#include "writer.h"

#include <assert.h>
#include <errno.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SHM_NAME     "/chat_dispatch_test"
#define TEST_DB_PATH "./build/test_dispatch.tmp.db"

/* --- big-endian helpers for payload inspection --- */

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t rd_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

/* Build "len (u16 BE) + bytes" string field. Returns bytes written. */
static uint32_t put_str(uint8_t *buf, const char *s) {
    size_t len = strlen(s);
    buf[0] = (uint8_t)(len >> 8);
    buf[1] = (uint8_t)(len & 0xFF);
    memcpy(buf + 2, s, len);
    return (uint32_t)len + 2;
}

/* --- fixture --- */

typedef struct {
    int cli;                /* client end of the socketpair (test reads) */
    int srv;                /* server end: dispatch writes responses here */
    Db *db;
    shm_global_t *shm;
    session_table_t sessions;
    int session_index;      /* the fixture connection's session slot */
    int writer_tx;          /* Writer queue: sender end (dispatch writes) */
    int writer_rx;          /* Writer queue: test reads queued datagrams */
    int bcast_tx;           /* broadcast channel: Worker end (dispatch writes) */
    int bcast_rx;           /* broadcast channel: test plays the Master */
} Fixture;

static void fixture_setup(Fixture *f) {
    unlink(TEST_DB_PATH);
    unlink(TEST_DB_PATH "-wal");
    unlink(TEST_DB_PATH "-shm");
    shm_destroy(SHM_NAME);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    f->cli = sv[0];
    f->srv = sv[1];
    int wq[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, wq) == 0);
    f->writer_tx = wq[0];
    f->writer_rx = wq[1];
    int bq[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, bq) == 0);
    f->bcast_tx = bq[0];
    f->bcast_rx = bq[1];

    assert(shm_create(SHM_NAME, 64, &f->shm) == SHM_OK);
    assert(db_open(TEST_DB_PATH, &f->db) == DB_OK);
    assert(db_init_schema(f->db) == DB_OK);
    assert(session_table_init(&f->sessions, 4, 4) == SESS_OK);
    int idx = session_add(&f->sessions, sv[0], 0);
    assert(idx >= 0);
    f->session_index = (uint32_t)idx;
}

static void fixture_teardown(Fixture *f) {
    close(f->cli);
    close(f->srv);
    if (f->writer_tx >= 0) close(f->writer_tx);
    close(f->writer_rx);
    if (f->bcast_tx >= 0) close(f->bcast_tx);
    close(f->bcast_rx);
    session_table_destroy(&f->sessions);
    db_close(f->db);
    shm_detach(f->shm);
    shm_destroy(SHM_NAME);
    unlink(TEST_DB_PATH);
    unlink(TEST_DB_PATH "-wal");
    unlink(TEST_DB_PATH "-shm");
}

static DispatchCtx ctx_of(Fixture *f) {
    DispatchCtx ctx;
    ctx.client_fd = f->srv;
    ctx.db = f->db;
    ctx.shm = f->shm;
    ctx.sessions = &f->sessions;
    ctx.writer_fd = f->writer_tx;
    ctx.bcast_fd = f->bcast_tx;
    return ctx;
}

/* Send one request packet, feed it to dispatch as the Worker would
 * (net_recv_packet on the server end + dispatch_packet), and return
 * the dispatch result. */
static int send_req(Fixture *f, uint16_t opcode, uint16_t seq,
                    const uint8_t *payload, uint32_t len) {
    uint8_t buf[PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD];
    int n = proto_encode(buf, sizeof(buf), opcode, seq, payload, len);
    assert(n > 0);
    assert(net_send_all(f->cli, buf, (size_t)n) == 0);

    PacketHeader hdr;
    static uint8_t pl[PROTO_MAX_PAYLOAD];
    int got = net_recv_packet(f->srv, &hdr, pl, sizeof(pl));
    if (got < 0) {
        return DISP_ERR;
    }
    DispatchCtx ctx = ctx_of(f);
    return dispatch_packet(&ctx, f->session_index, &hdr, pl, (uint32_t)got);
}

/* Receive and decode one response packet. */
static void recv_resp(Fixture *f, PacketHeader *hdr, uint8_t *payload,
                      size_t cap) {
    int n = net_recv_packet(f->cli, hdr, payload, cap);
    assert(n >= 0);
}

/* --- dispatch: register --- */

static void test_register_ok_and_duplicate(Fixture *f) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "alice");
    n += put_str(payload + n, "secret1");
    n += put_str(payload + n, "Alice");
    send_req(f, OP_REGISTER_REQ, 1, payload, n);

    PacketHeader hdr;
    uint8_t resp[256];
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_REGISTER_RESP);
    assert(hdr.seq == 1);
    assert(rd_u16(resp) == 0);        /* OK */
    assert(rd_u32(resp + 2) == 1);    /* user_id */

    /* duplicate */
    send_req(f, OP_REGISTER_REQ, 2, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_REGISTER_RESP);
    assert(rd_u16(resp) == 2);        /* ACCOUNT_EXISTS */

    /* connection preserved: another valid register still works */
    n = 0;
    n += put_str(payload + n, "bob");
    n += put_str(payload + n, "secret2");
    n += put_str(payload + n, "Bob");
    send_req(f, OP_REGISTER_REQ, 3, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);
    assert(rd_u32(resp + 2) == 2);
}

static void test_register_truncated_payload(Fixture *f) {
    /* header says 4 payload bytes, but the account string claims 20 */
    uint8_t payload[4] = {0x00, 0x14, 'a', 'b'};

    int rc = send_req(f, OP_REGISTER_REQ, 7, payload, 4);
    assert(rc == DISP_CLOSE);

    PacketHeader hdr;
    uint8_t resp[256];
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(rd_u16(resp) == 1); /* PROTO_ERR */
    assert(hdr.seq == 7);
}

static void test_register_invalid_content(Fixture *f) {
    uint8_t payload[512];
    PacketHeader hdr;
    uint8_t resp[256];

    /* empty account */
    uint32_t n = 0;
    n += put_str(payload + n, "");
    n += put_str(payload + n, "secret");
    n += put_str(payload + n, "X");
    send_req(f, OP_REGISTER_REQ, 1, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_REGISTER_RESP);
    assert(rd_u16(resp) == 9); /* INVALID_INPUT */

    /* over-long account (65 bytes) */
    char big[66];
    memset(big, 'a', 65);
    big[65] = '\0';
    n = 0;
    n += put_str(payload + n, big);
    n += put_str(payload + n, "secret");
    n += put_str(payload + n, "X");
    send_req(f, OP_REGISTER_REQ, 2, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 9); /* INVALID_INPUT */

    /* connection preserved */
    n = 0;
    n += put_str(payload + n, "ok");
    n += put_str(payload + n, "secret");
    n += put_str(payload + n, "Ok");
    send_req(f, OP_REGISTER_REQ, 3, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);
}

/* --- dispatch: login --- */

static void login_with(Fixture *f, const char *account, const char *password,
                       uint16_t seq, PacketHeader *hdr, uint8_t *resp,
                       size_t cap) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, account);
    n += put_str(payload + n, password);
    send_req(f, OP_LOGIN_REQ, seq, payload, n);
    recv_resp(f, hdr, resp, cap);
}

static void test_login_ok(Fixture *f) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "carol");
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, "Carol");
    send_req(f, OP_REGISTER_REQ, 1, payload, n);
    PacketHeader hdr;
    uint8_t resp[256];
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);

    login_with(f, "carol", "pw-123", 2, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_LOGIN_RESP);
    assert(hdr.seq == 2);
    assert(rd_u16(resp) == 0);              /* OK */
    assert(rd_u32(resp + 2) == 1);          /* user_id */
    uint16_t ulen = rd_u16(resp + 6);
    assert(ulen == 5 && memcmp(resp + 8, "Carol", 5) == 0);

    /* session identity updated */
    assert(session_get(&f->sessions, f->session_index)->user_id == 1);
    /* online_users counted on successful login (heartbeat unit §4) */
    assert(f->shm->online_users == 1);
    /* failure counter cleared */
    assert(f->shm->accounts[1].fail_count == 0);
}

static void test_login_wrong_password_records_fail(Fixture *f) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "dave");
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, "Dave");
    send_req(f, OP_REGISTER_REQ, 1, payload, n);
    PacketHeader hdr;
    uint8_t resp[256];
    recv_resp(f, &hdr, resp, sizeof(resp));

    login_with(f, "dave", "wrong", 2, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_LOGIN_RESP);
    assert(rd_u16(resp) == 1); /* INVALID_CREDENTIALS */
    assert(f->shm->accounts[1].fail_count == 1);

    /* second wrong attempt accumulates */
    login_with(f, "dave", "wrong2", 3, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 1);
    assert(f->shm->accounts[1].fail_count == 2);
}

static void test_login_blocked_after_five(Fixture *f) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "erin");
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, "Erin");
    send_req(f, OP_REGISTER_REQ, 1, payload, n);
    PacketHeader hdr;
    uint8_t resp[256];
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);

    for (int i = 0; i < 5; i++) {
        login_with(f, "erin", "wrong", (uint16_t)(2 + i), &hdr, resp,
                   sizeof(resp));
        assert(rd_u16(resp) == 1); /* still INVALID_CREDENTIALS */
    }
    assert(f->shm->accounts[1].fail_count == 5);

    /* now blocked: even the correct password is refused */
    login_with(f, "erin", "pw-123", 99, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 3); /* ACCOUNT_BLOCKED */
    /* session not logged in */
    assert(session_get(&f->sessions, f->session_index)->user_id == 0);
}

static void test_login_unknown_account(Fixture *f) {
    PacketHeader hdr;
    uint8_t resp[256];
    login_with(f, "ghost", "whatever", 1, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_LOGIN_RESP);
    assert(rd_u16(resp) == 1); /* INVALID_CREDENTIALS, same as wrong password */
    /* nothing crashed; the one packet we sent was counted */
    assert(f->shm->total_requests == 1);
}

/* --- dispatch: routing / authorization --- */

static void test_unauthorized_and_unimplemented(Fixture *f) {
    PacketHeader hdr;
    uint8_t resp[256];

    /* not logged in: room op -> UNAUTHORIZED (2), seq echoed */
    send_req(f, OP_ROOM_LIST_REQ, 5, NULL, 0);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(hdr.seq == 5);
    assert(rd_u16(resp) == 2);

    /* log in, then an unimplemented-but-authorized op */
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "frank");
    n += put_str(payload + n, "pw");
    n += put_str(payload + n, "Frank");
    send_req(f, OP_REGISTER_REQ, 6, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    login_with(f, "frank", "pw", 7, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);

    send_req(f, OP_MSG_PUSH, 8, NULL, 0); /* server-only opcode */
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(hdr.seq == 8);
    assert(rd_u16(resp) == 5); /* INTERNAL_ERROR: not implemented yet */

    /* connection still alive both times: fixture teardown proves it */
}

static void test_total_requests_counts(Fixture *f) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "g");
    n += put_str(payload + n, "p");
    n += put_str(payload + n, "G");
    PacketHeader hdr;
    uint8_t resp[256];

    send_req(f, OP_REGISTER_REQ, 1, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(f->shm->total_requests == 1);

    send_req(f, OP_ROOM_LIST_REQ, 2, NULL, 0);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(f->shm->total_requests == 2);

    /* PONG is absorbed silently: no response packet. Prove it by sending
     * a request after it — the first response must be that request's,
     * not a stray PONG reply. */
    send_req(f, OP_PONG, 3, NULL, 0);
    assert(f->shm->total_requests == 3);
    send_req(f, OP_ROOM_LIST_REQ, 4, NULL, 0);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(hdr.seq == 4);
    assert(f->shm->total_requests == 4);
}

/* --- dispatch: server info --- */

static uint64_t rd_u64(const uint8_t *p) {
    return ((uint64_t)rd_u32(p) << 32) | rd_u32(p + 4);
}

static void test_server_info_unauthenticated(Fixture *f) {
    PacketHeader hdr;
    uint8_t resp[64];

    /* seed shared state: two users online, three rooms */
    assert(shm_online_add(f->shm) == SHM_OK);
    assert(shm_online_add(f->shm) == SHM_OK);
    f->shm->total_rooms = 3;

    /* not logged in: still answered (packet.md 4.1 whitelist) */
    int rc = send_req(f, OP_SERVER_INFO_REQ, 11, NULL, 0);
    assert(rc == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 16);
    assert(hdr.opcode == OP_SERVER_INFO_RESP);
    assert(hdr.seq == 11);
    assert(rd_u32(resp) == 2);        /* online_users */
    assert(rd_u32(resp + 4) == 3);    /* total_rooms */
    assert(rd_u64(resp + 8) == 1);    /* total_requests includes this one */

    /* second call: counter advances, connection preserved */
    send_req(f, OP_SERVER_INFO_REQ, 12, NULL, 0);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 16);
    assert(hdr.seq == 12);
    assert(rd_u64(resp + 8) == 2);
}

/* --- dispatch: logout --- */

static void test_logout(Fixture *f) {
    PacketHeader hdr;
    uint8_t resp[256];

    /* not logged in: UNAUTHORIZED, connection kept (DISP_OK) */
    int rc = send_req(f, OP_LOGOUT, 3, NULL, 0);
    assert(rc == DISP_OK);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(hdr.seq == 3);
    assert(rd_u16(resp) == 2); /* UNAUTHORIZED */

    /* log in */
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, "hank");
    n += put_str(payload + n, "pw");
    n += put_str(payload + n, "Hank");
    send_req(f, OP_REGISTER_REQ, 4, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    login_with(f, "hank", "pw", 5, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);
    assert(f->shm->online_users == 1);

    /* logged in: caller must close, and NO packet is sent back */
    rc = send_req(f, OP_LOGOUT, 6, NULL, 0);
    assert(rc == DISP_CLOSE);
    close(f->srv);          /* what the Worker does next */
    f->srv = -1;
    assert(net_recv_packet(f->cli, &hdr, resp, sizeof(resp)) < 0); /* EOF */

    /* dispatch leaves online_users / session teardown to the Worker */
    assert(f->shm->online_users == 1);
}

/* --- dispatch: rooms (list / create) --- */

static void login_as(Fixture *f, const char *account) {
    uint8_t payload[512];
    uint32_t n = 0;
    PacketHeader hdr;
    uint8_t resp[256];
    n += put_str(payload + n, account);
    n += put_str(payload + n, "pw");
    n += put_str(payload + n, account);
    send_req(f, OP_REGISTER_REQ, 1, payload, n);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);
    login_with(f, account, "pw", 2, &hdr, resp, sizeof(resp));
    assert(rd_u16(resp) == 0);
}

/* Send OP_ROOM_CREATE_REQ and return the dispatch result; the response is
 * left for the caller to read. */
static int create_room_req(Fixture *f, uint16_t seq, const char *name,
                           uint8_t is_private, const char *password) {
    uint8_t payload[512];
    uint32_t n = 0;
    n += put_str(payload + n, name);
    payload[n++] = is_private;
    n += put_str(payload + n, password);
    return send_req(f, OP_ROOM_CREATE_REQ, seq, payload, n);
}

static uint16_t create_room_status(Fixture *f, uint16_t seq, const char *name,
                                   uint8_t is_private, const char *password,
                                   uint32_t *room_id) {
    PacketHeader hdr;
    uint8_t resp[64];
    assert(create_room_req(f, seq, name, is_private, password) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n >= 2);
    assert(hdr.opcode == OP_ROOM_CREATE_RESP);
    assert(hdr.seq == seq);
    uint16_t st = rd_u16(resp);
    if (st == 0) {
        assert(n == 6);
        *room_id = rd_u32(resp + 2);
    } else {
        assert(n == 2);
    }
    return st;
}

static void test_room_requires_login(Fixture *f) {
    PacketHeader hdr;
    uint8_t resp[64];
    assert(create_room_req(f, 1, "lobby", 0, "") == DISP_OK);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 2);

    uint8_t kw[2] = {0, 0};
    assert(send_req(f, OP_ROOM_LIST_REQ, 2, kw, 2) == DISP_OK);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 2);
    assert(f->shm->total_rooms == 0);
}

static void test_room_create(Fixture *f) {
    login_as(f, "alice");
    uint32_t id = 0;

    assert(create_room_status(f, 10, "lobby", 0, "", &id) == 0);
    assert(id == 1);
    assert(f->shm->total_rooms == 1);

    /* duplicate name: ROOM_NAME_EXISTS, counter unchanged */
    assert(create_room_status(f, 11, "lobby", 0, "", &id) == 4);
    assert(f->shm->total_rooms == 1);

    /* private room with a password; public room's password is ignored */
    assert(create_room_status(f, 12, "vip", 1, "pw", &id) == 0);
    assert(id == 2);
    assert(create_room_status(f, 13, "open", 0, "ignored", &id) == 0);
    assert(f->shm->total_rooms == 3);

    /* INVALID_INPUT: private without password, empty name, bad flag */
    assert(create_room_status(f, 14, "vip2", 1, "", &id) == 9);
    assert(create_room_status(f, 15, "", 0, "", &id) == 9);
    assert(create_room_status(f, 16, "weird", 2, "", &id) == 9);
    char big[66];
    memset(big, 'n', 65); big[65] = '\0';
    assert(create_room_status(f, 17, big, 0, "", &id) == 9);
    assert(f->shm->total_rooms == 3);

    /* truncated payload: PROTO_ERR + close */
    uint8_t bad[4] = {0x00, 0x14, 'a', 'b'};
    PacketHeader hdr;
    uint8_t resp[64];
    assert(send_req(f, OP_ROOM_CREATE_REQ, 18, bad, 4) == DISP_CLOSE);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && hdr.seq == 18);
    assert(rd_u16(resp) == 1);
}

/* Parse a room-list response; fills names[i] / privs[i], returns count. */
static uint32_t read_room_list(Fixture *f, uint16_t seq, char names[][65],
                               uint8_t *privs, uint32_t max) {
    PacketHeader hdr;
    static uint8_t resp[PROTO_MAX_PAYLOAD];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n >= 2);
    assert(hdr.opcode == OP_ROOM_LIST_RESP && hdr.seq == seq);
    assert(rd_u16(resp) == 0);
    uint32_t count = rd_u32(resp + 2);
    uint32_t cur = 6;
    assert(count <= max);
    for (uint32_t i = 0; i < count; i++) {
        assert(rd_u32(resp + cur) >= 1); /* room_id */
        cur += 4;
        uint16_t len = rd_u16(resp + cur);
        cur += 2;
        assert(len <= 64);
        memcpy(names[i], resp + cur, len);
        names[i][len] = '\0';
        cur += len;
        assert(rd_u32(resp + cur) == 0);     /* member_count (4a: 0) */
        cur += 4;
        privs[i] = resp[cur++];
    }
    assert(cur == (uint32_t)n);
    return count;
}

static void test_room_list(Fixture *f) {
    login_as(f, "bob");
    uint32_t id = 0;
    assert(create_room_status(f, 20, "lobby", 0, "", &id) == 0);
    assert(create_room_status(f, 21, "vip", 1, "pw", &id) == 0);
    assert(create_room_status(f, 22, "music", 0, "", &id) == 0);

    char names[8][65];
    uint8_t privs[8];
    uint8_t payload[80];
    uint32_t n;

    /* empty keyword: everything, private flagged */
    n = put_str(payload, "");
    assert(send_req(f, OP_ROOM_LIST_REQ, 30, payload, n) == DISP_OK);
    assert(read_room_list(f, 30, names, privs, 8) == 3);
    assert(strcmp(names[0], "lobby") == 0 && privs[0] == 0);
    assert(strcmp(names[1], "vip") == 0 && privs[1] == 1);
    assert(strcmp(names[2], "music") == 0 && privs[2] == 0);

    /* keyword filter */
    n = put_str(payload, "us");
    assert(send_req(f, OP_ROOM_LIST_REQ, 31, payload, n) == DISP_OK);
    assert(read_room_list(f, 31, names, privs, 8) == 1);
    assert(strcmp(names[0], "music") == 0);

    /* no match: OK with zero rooms */
    n = put_str(payload, "zzz");
    assert(send_req(f, OP_ROOM_LIST_REQ, 32, payload, n) == DISP_OK);
    PacketHeader hdr;
    uint8_t resp[64];
    assert(net_recv_packet(f->cli, &hdr, resp, sizeof(resp)) == 6);
    assert(rd_u16(resp) == 0 && rd_u32(resp + 2) == 0);

    /* keyword too long: INVALID_INPUT, connection kept */
    char big[66];
    memset(big, 'k', 65); big[65] = '\0';
    n = put_str(payload, big);
    assert(send_req(f, OP_ROOM_LIST_REQ, 33, payload, n) == DISP_OK);
    assert(net_recv_packet(f->cli, &hdr, resp, sizeof(resp)) == 2);
    assert(hdr.opcode == OP_ROOM_LIST_RESP && rd_u16(resp) == 9);

    /* missing keyword field: PROTO_ERR + close */
    assert(send_req(f, OP_ROOM_LIST_REQ, 34, NULL, 0) == DISP_CLOSE);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 1);
}

/* --- dispatch: rooms (join / leave) --- */

static int join_req(Fixture *f, uint16_t seq, uint32_t room_id,
                    const char *password) {
    uint8_t payload[200];
    uint32_t n = 0;
    payload[n++] = (uint8_t)(room_id >> 24);
    payload[n++] = (uint8_t)(room_id >> 16);
    payload[n++] = (uint8_t)(room_id >> 8);
    payload[n++] = (uint8_t)(room_id & 0xFF);
    n += put_str(payload + n, password);
    return send_req(f, OP_ROOM_JOIN_REQ, seq, payload, n);
}

/* Join and return the status; *members receives member_count on success. */
static uint16_t join_status(Fixture *f, uint16_t seq, uint32_t room_id,
                            const char *password, uint32_t *members) {
    PacketHeader hdr;
    uint8_t resp[64];
    assert(join_req(f, seq, room_id, password) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ROOM_JOIN_RESP && hdr.seq == seq);
    uint16_t st = rd_u16(resp);
    if (st == 0) {
        assert(n == 6);
        *members = rd_u32(resp + 2);
    } else {
        assert(n == 2);
    }
    return st;
}

static int leave_req(Fixture *f, uint16_t seq, uint32_t room_id) {
    uint8_t payload[4] = {(uint8_t)(room_id >> 24), (uint8_t)(room_id >> 16),
                          (uint8_t)(room_id >> 8), (uint8_t)(room_id & 0xFF)};
    return send_req(f, OP_ROOM_LEAVE, seq, payload, 4);
}

static int in_room(Fixture *f, uint32_t room_id) {
    session_t *s = session_get(&f->sessions, (uint32_t)f->session_index);
    for (uint32_t i = 0; i < s->room_count; i++) {
        if (s->rooms[i] == room_id) {
            return 1;
        }
    }
    return 0;
}

static void test_room_join(Fixture *f) {
    login_as(f, "carol");
    uint32_t pub = 0, priv = 0, members = 0;
    assert(create_room_status(f, 40, "lobby", 0, "", &pub) == 0);
    assert(create_room_status(f, 41, "vip", 1, "right", &priv) == 0);

    /* another connection of this Worker already in the public room */
    int other = session_add(&f->sessions, 900, 0);
    assert(other >= 0);
    assert(session_join_room(session_get(&f->sessions, (uint32_t)other),
                             pub) == SESS_OK);

    /* public join: ok, count includes both connections */
    assert(join_status(f, 42, pub, "", &members) == 0);
    assert(members == 2);
    assert(in_room(f, pub));

    /* idempotent: same count, no duplicate entry */
    assert(join_status(f, 43, pub, "", &members) == 0);
    assert(members == 2);
    assert(session_get(&f->sessions, (uint32_t)f->session_index)->room_count
           == 1);

    /* unknown room */
    assert(join_status(f, 44, 9999, "", &members) == 5);

    /* private: required / wrong / right */
    assert(join_status(f, 45, priv, "", &members) == 6);
    assert(join_status(f, 46, priv, "wrong", &members) == 7);
    assert(!in_room(f, priv));
    assert(join_status(f, 47, priv, "right", &members) == 0);
    assert(members == 1);
    assert(in_room(f, priv));

    /* truncated payload: PROTO_ERR + close */
    PacketHeader hdr;
    uint8_t resp[64];
    uint8_t bad[3] = {0, 0, 1};
    assert(send_req(f, OP_ROOM_JOIN_REQ, 48, bad, 3) == DISP_CLOSE);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 1);
}

static void test_room_join_session_full(Fixture *f) {
    login_as(f, "dave");
    uint32_t id = 0, members = 0;
    char name[16];
    /* fixture sessions hold at most 4 rooms */
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "room%d", i);
        assert(create_room_status(f, (uint16_t)(50 + i), name, 0, "", &id) == 0);
        uint16_t st = join_status(f, (uint16_t)(60 + i), id, "", &members);
        assert(st == (i < 4 ? 0 : 10)); /* 5th: INTERNAL_ERROR */
    }
}

static void test_room_leave(Fixture *f) {
    login_as(f, "erin2");
    uint32_t pub = 0, members = 0;
    assert(create_room_status(f, 70, "lobby", 0, "", &pub) == 0);
    assert(join_status(f, 71, pub, "", &members) == 0);
    assert(in_room(f, pub));

    /* leave: no response packet, membership gone */
    assert(leave_req(f, 72, pub) == DISP_OK);
    assert(!in_room(f, pub));

    /* leaving again / unknown room: silent, still OK */
    assert(leave_req(f, 73, pub) == DISP_OK);
    assert(leave_req(f, 74, 9999) == DISP_OK);

    /* no stray response was queued: the next response is the next request's */
    PacketHeader hdr;
    uint8_t resp[64];
    assert(join_status(f, 75, pub, "", &members) == 0);
    assert(members == 1);

    /* truncated payload: PROTO_ERR + close */
    uint8_t bad[2] = {0, 1};
    assert(send_req(f, OP_ROOM_LEAVE, 76, bad, 2) == DISP_CLOSE);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 1);
}

static void test_room_join_leave_require_login(Fixture *f) {
    PacketHeader hdr;
    uint8_t resp[64];
    assert(join_req(f, 80, 1, "") == DISP_OK);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 2);
    assert(leave_req(f, 81, 1) == DISP_OK);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 2);
}

/* --- dispatch: messages (OP_MSG_SEND, in-Worker push) --- */

static int msg_send_req(Fixture *f, uint16_t seq, uint32_t room_id,
                        const char *content, size_t content_len) {
    static uint8_t payload[4 + 2 + 5000];
    uint32_t n = 0;
    payload[n++] = (uint8_t)(room_id >> 24);
    payload[n++] = (uint8_t)(room_id >> 16);
    payload[n++] = (uint8_t)(room_id >> 8);
    payload[n++] = (uint8_t)(room_id & 0xFF);
    payload[n++] = (uint8_t)(content_len >> 8);
    payload[n++] = (uint8_t)(content_len & 0xFF);
    memcpy(payload + n, content, content_len);
    n += (uint32_t)content_len;
    return send_req(f, OP_MSG_SEND, seq, payload, n);
}

/* A second connection of the same Worker: own socketpair, own session. The
 * test reads pushes from peer[1]. */
typedef struct {
    int srv;   /* in the session table */
    int rd;    /* test reads pushes here */
    int index;
} Peer;

static Peer add_peer(Fixture *f, uint32_t user_id, uint32_t room_id) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    Peer p = {sv[0], sv[1], session_add(&f->sessions, sv[0], 0)};
    assert(p.index >= 0);
    session_t *s = session_get(&f->sessions, (uint32_t)p.index);
    session_set_user(s, user_id);
    if (room_id != 0) {
        assert(session_join_room(s, room_id) == SESS_OK);
    }
    return p;
}

static void peer_close(Peer *p) {
    if (p->srv >= 0) close(p->srv);
    if (p->rd >= 0) close(p->rd);
    p->srv = p->rd = -1;
}

/* 1 if nothing is waiting to be read on fd. */
static int nothing_pending(int fd) {
    uint8_t b;
    return recv(fd, &b, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN;
}

static void test_msg_send_checks(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    PacketHeader hdr;
    uint8_t resp[64];

    /* not a member yet */
    assert(msg_send_req(f, 11, room, "hi", 2) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 2 && hdr.opcode == OP_MSG_ACK && hdr.seq == 11);
    assert(rd_u16(resp) == 8); /* NOT_ROOM_MEMBER */

    assert(join_status(f, 12, room, "", &members) == 0);

    /* empty / oversize content */
    assert(msg_send_req(f, 13, room, "", 0) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 2 && rd_u16(resp) == 9); /* INVALID_INPUT */
    static char big[4097];
    memset(big, 'x', sizeof(big));
    assert(msg_send_req(f, 14, room, big, 4097) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 2 && rd_u16(resp) == 9);

    /* exactly 4096 is fine */
    assert(msg_send_req(f, 15, room, big, 4096) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && rd_u16(resp) == 0);

    /* truncated payload: PROTO_ERR + close */
    uint8_t bad[5] = {0, 0, 0, 1, 0};
    assert(send_req(f, OP_MSG_SEND, 16, bad, 5) == DISP_CLOSE);
    recv_resp(f, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 1);
}

static void test_msg_send_pushes_to_room(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, other_room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(create_room_status(f, 11, "other", 0, "", &other_room) == 0);
    assert(join_status(f, 12, room, "", &members) == 0);

    Peer a = add_peer(f, 77, room);        /* in the room */
    Peer b = add_peer(f, 78, room);        /* in the room */
    Peer c = add_peer(f, 79, other_room);  /* elsewhere */

    assert(msg_send_req(f, 20, room, "hello", 5) == DISP_OK);

    /* sender: ACK with a plausible wall-clock timestamp */
    PacketHeader hdr;
    uint8_t resp[64];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && hdr.seq == 20);
    assert(rd_u16(resp) == 0);
    uint64_t ts = rd_u64(resp + 2);
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t now_ms = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    assert(ts <= now_ms && now_ms - ts < 5000);
    /* the sender is not pushed its own message */
    assert(nothing_pending(f->cli));

    /* both room members get the identical push (seq 0) */
    int fds[2] = {a.rd, b.rd};
    for (int i = 0; i < 2; i++) {
        uint8_t push[128];
        n = net_recv_packet(fds[i], &hdr, push, sizeof(push));
        assert(hdr.opcode == OP_MSG_PUSH && hdr.seq == 0);
        assert(rd_u32(push) == room);
        assert(rd_u16(push + 4) == 5 && memcmp(push + 6, "alice", 5) == 0);
        assert(rd_u64(push + 11) == ts);
        assert(rd_u16(push + 19) == 5 && memcmp(push + 21, "hello", 5) == 0);
        assert(n == 26);
    }
    /* a connection in another room hears nothing */
    assert(nothing_pending(c.rd));

    /* a peer that vanished does not break the send */
    close(a.rd);
    a.rd = -1;
    assert(msg_send_req(f, 21, room, "again", 5) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && rd_u16(resp) == 0 && hdr.seq == 21);
    uint8_t push[128];
    n = net_recv_packet(b.rd, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH && memcmp(push + 21, "again", 5) == 0);

    peer_close(&a);
    peer_close(&b);
    peer_close(&c);
}

/* --- dispatch: messages -> Writer queue (docs/dispatch.md 3.12) --- */

static void test_msg_send_enqueues_for_persistence(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    Peer a = add_peer(f, 77, room);

    assert(msg_send_req(f, 12, room, "persist me", 10) == DISP_OK);
    PacketHeader hdr;
    uint8_t resp[64];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
    uint64_t ts = rd_u64(resp + 2);

    /* exactly one datagram reached the Writer queue, matching the ACK */
    uint8_t dg[sizeof(WriterMsgHeader) + 64];
    ssize_t r = recv(f->writer_rx, dg, sizeof(dg), MSG_DONTWAIT);
    assert(r == (ssize_t)(sizeof(WriterMsgHeader) + 10));
    WriterMsgHeader h;
    memcpy(&h, dg, sizeof(h));
    assert(h.room_id == room);
    assert(h.sender_id == 1); /* alice's user_id */
    assert(h.server_ts_ms == ts);
    assert(h.content_len == 10);
    assert(memcmp(dg + sizeof(h), "persist me", 10) == 0);
    assert(nothing_pending(f->writer_rx));

    /* rejected sends never reach the queue */
    assert(msg_send_req(f, 13, room, "", 0) == DISP_OK);
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(msg_send_req(f, 14, 9999, "x", 1) == DISP_OK);
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(nothing_pending(f->writer_rx));

    peer_close(&a);
}

static void test_msg_send_queue_full(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    Peer a = add_peer(f, 77, room);

    /* clog the queue until the Writer would be refused */
    static char big[DB_MSG_CONTENT_MAX];
    memset(big, 'x', sizeof(big));
    DbMessage filler = {room, 1, 1, big, DB_MSG_CONTENT_MAX};
    int rc = WRITER_OK;
    for (int i = 0; i < 100000 && rc == WRITER_OK; i++) {
        rc = writer_send(f->writer_tx, &filler);
    }
    assert(rc == WRITER_ERR_FULL);

    /* QUEUE_FULL (3): an ERROR_RESP echoing seq; nothing pushed, no ACK */
    PacketHeader hdr;
    uint8_t resp[64];
    assert(msg_send_req(f, 20, room, "dropped", 7) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n >= 2 && hdr.opcode == OP_ERROR_RESP && hdr.seq == 20);
    assert(rd_u16(resp) == 3);
    assert(nothing_pending(f->cli));
    assert(nothing_pending(a.rd));

    /* once the Writer catches up the very same send succeeds */
    uint8_t sink[sizeof(WriterMsgHeader) + DB_MSG_CONTENT_MAX];
    while (recv(f->writer_rx, sink, sizeof(sink), MSG_DONTWAIT) > 0) {
    }
    assert(msg_send_req(f, 21, room, "retry", 5) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
    uint8_t push[128];
    net_recv_packet(a.rd, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH);

    peer_close(&a);
}

static void test_msg_send_without_writer(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);

    /* no Writer attached: persistence is skipped, the send still works */
    close(f->writer_tx);
    f->writer_tx = -1;
    assert(msg_send_req(f, 12, room, "hi", 2) == DISP_OK);
    PacketHeader hdr;
    uint8_t resp[64];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
}

/* --- dispatch: cross-Worker broadcast (docs/broadcast.md) --- */

static void test_msg_send_broadcasts(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    Peer a = add_peer(f, 77, room);

    assert(msg_send_req(f, 12, room, "hello", 5) == DISP_OK);
    PacketHeader hdr;
    uint8_t resp[64];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
    uint64_t ts = rd_u64(resp + 2);

    /* the local peer's push payload ... */
    uint8_t push[128];
    int pn = net_recv_packet(a.rd, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH && pn == 26);

    /* ... is exactly the one datagram handed to the Master */
    uint8_t dg[128];
    ssize_t r = recv(f->bcast_rx, dg, sizeof(dg), MSG_DONTWAIT);
    assert(r == pn && memcmp(dg, push, (size_t)pn) == 0);
    assert(rd_u32(dg) == room && rd_u64(dg + 11) == ts);
    assert(nothing_pending(f->bcast_rx));

    /* rejected sends are not broadcast */
    assert(msg_send_req(f, 13, room, "", 0) == DISP_OK);
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(msg_send_req(f, 14, 9999, "x", 1) == DISP_OK);
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(nothing_pending(f->bcast_rx));

    peer_close(&a);
}

static void test_msg_send_broadcast_full(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    Peer a = add_peer(f, 77, room);

    /* clog the channel until a send would block */
    static uint8_t junk[4096];
    memset(junk, 'j', sizeof(junk));
    ssize_t rc = 0;
    for (int i = 0; i < 100000 && rc >= 0; i++) {
        rc = send(f->bcast_tx, junk, sizeof(junk), MSG_DONTWAIT);
    }
    assert(rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

    /* best-effort: the sender still gets its ACK, local peers still hear it */
    assert(msg_send_req(f, 20, room, "still ok", 8) == DISP_OK);
    PacketHeader hdr;
    uint8_t resp[64];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
    uint8_t push[128];
    net_recv_packet(a.rd, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH);

    peer_close(&a);
}

static void test_msg_send_without_bcast(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);

    close(f->bcast_tx);
    f->bcast_tx = -1; /* no channel: nothing is broadcast, the send works */
    assert(msg_send_req(f, 12, room, "hi", 2) == DISP_OK);
    PacketHeader hdr;
    uint8_t resp[64];
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
}

/* A broadcast payload as another Worker would have produced it. */
static uint32_t make_push(uint8_t *out, uint32_t room, const char *name,
                          uint64_t ts, const char *text) {
    uint32_t n = 0;
    for (int i = 0; i < 4; i++) out[n++] = (uint8_t)(room >> (24 - 8 * i));
    n += put_str(out + n, name);
    for (int i = 0; i < 8; i++) out[n++] = (uint8_t)(ts >> (56 - 8 * i));
    n += put_str(out + n, text);
    return n;
}

static void test_deliver_push(Fixture *f) {
    Peer a = add_peer(f, 77, 5);   /* in room 5 */
    Peer b = add_peer(f, 78, 5);   /* in room 5 */
    Peer c = add_peer(f, 79, 6);   /* in room 6 */

    uint8_t buf[128];
    uint32_t n = make_push(buf, 5, "zed", 1234567890123ULL, "from afar");
    DispatchCtx ctx = ctx_of(f);
    assert(dispatch_deliver_push(&ctx, buf, n) == 2);

    PacketHeader hdr;
    uint8_t got[128];
    int fds[2] = {a.rd, b.rd};
    for (int i = 0; i < 2; i++) {
        int gn = net_recv_packet(fds[i], &hdr, got, sizeof(got));
        assert(hdr.opcode == OP_MSG_PUSH && hdr.seq == 0);
        assert((uint32_t)gn == n && memcmp(got, buf, n) == 0);
    }
    assert(nothing_pending(c.rd));
    assert(nothing_pending(f->cli)); /* the fixture's own session is in no room */

    /* a connection that vanished is skipped, the others still get it */
    close(a.rd);
    a.rd = -1;
    assert(dispatch_deliver_push(&ctx, buf, n) >= 1);
    int gn = net_recv_packet(b.rd, &hdr, got, sizeof(got));
    assert((uint32_t)gn == n);

    /* too short to carry a room id: ignored */
    assert(dispatch_deliver_push(&ctx, buf, 3) == 0);
    assert(dispatch_deliver_push(&ctx, buf, 0) == 0);
    assert(nothing_pending(b.rd));

    peer_close(&a);
    peer_close(&b);
    peer_close(&c);
}

/* --- dispatch: history (OP_HISTORY_REQ, docs/dispatch.md 3.13) --- */

static int history_req(Fixture *f, uint16_t seq, uint32_t room_id,
                       uint32_t limit) {
    uint8_t payload[8];
    for (int i = 0; i < 4; i++) {
        payload[i] = (uint8_t)(room_id >> (24 - 8 * i));
        payload[4 + i] = (uint8_t)(limit >> (24 - 8 * i));
    }
    return send_req(f, OP_HISTORY_REQ, seq, payload, 8);
}

/* Store `n` messages for sender 1 straight into the DB: message i has
 * timestamp 1000 + i and content "m<i>" padded with 'x' to `len` bytes. */
static void seed_messages(Fixture *f, uint32_t room, int n, uint32_t len) {
    static char text[DB_MSG_CONTENT_MAX];
    for (int i = 0; i < n; i++) {
        memset(text, 'x', len);
        int w = snprintf(text, len, "m%d", i);
        if ((uint32_t)w < len) text[w] = 'x'; /* snprintf wrote a NUL */
        DbMessage m = {room, 1, 1000 + (uint64_t)i, text, len};
        assert(db_insert_messages(f->db, &m, 1) == DB_OK);
    }
}

/* Parse an OP_HISTORY_RESP body: returns count; names/ts/contents-prefix of
 * entry k go to the out arrays when non-NULL. */
static uint32_t parse_history(const uint8_t *p, uint32_t room,
                              uint64_t *ts, char first_char[][8],
                              size_t cap) {
    assert(rd_u16(p) == 0);
    assert(rd_u32(p + 2) == room);
    uint32_t count = rd_u32(p + 6);
    uint32_t off = 10;
    for (uint32_t k = 0; k < count; k++) {
        uint16_t nl = rd_u16(p + off);
        assert(nl == 5 && memcmp(p + off + 2, "alice", 5) == 0);
        off += 2 + nl;
        uint64_t t = rd_u64(p + off);
        off += 8;
        uint16_t cl = rd_u16(p + off);
        off += 2;
        if (k < cap) {
            if (ts) ts[k] = t;
            if (first_char) {
                size_t c = cl < 7 ? cl : 7;
                memcpy(first_char[k], p + off, c);
                first_char[k][c] = '\0';
            }
        }
        off += cl;
    }
    return count;
}

static void test_history_basic_and_limit(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    seed_messages(f, room, 3, 4);

    static uint8_t resp[PROTO_MAX_PAYLOAD];
    PacketHeader hdr;
    uint64_t ts[8];
    char txt[8][8];

    /* limit 0 = default: all 3, oldest first, echoing seq */
    assert(history_req(f, 20, room, 0) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n > 0 && hdr.opcode == OP_HISTORY_RESP && hdr.seq == 20);
    assert(parse_history(resp, room, ts, txt, 8) == 3);
    assert(ts[0] == 1000 && ts[1] == 1001 && ts[2] == 1002);
    assert(strcmp(txt[0], "m0xx") == 0 && strcmp(txt[2], "m2xx") == 0);

    /* limit 2: the newest two, still oldest first */
    assert(history_req(f, 21, room, 2) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(parse_history(resp, room, ts, txt, 8) == 2);
    assert(ts[0] == 1001 && ts[1] == 1002);

    /* an empty room is a valid, empty answer */
    uint32_t empty = 0;
    assert(create_room_status(f, 22, "quiet", 0, "", &empty) == 0);
    assert(join_status(f, 23, empty, "", &members) == 0);
    assert(history_req(f, 24, empty, 0) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 10 && parse_history(resp, empty, NULL, NULL, 0) == 0);
}

static void test_history_limit_rules(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    seed_messages(f, room, 205, 4);

    static uint8_t resp[PROTO_MAX_PAYLOAD];
    PacketHeader hdr;
    uint64_t ts[256];

    assert(history_req(f, 20, room, 0) == DISP_OK); /* default 50 */
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(parse_history(resp, room, ts, NULL, 256) == 50);
    assert(ts[49] == 1000 + 204); /* newest last */

    assert(history_req(f, 21, room, 1000) == DISP_OK); /* clamped to 200 */
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(parse_history(resp, room, ts, NULL, 256) == 200);
    assert(ts[0] == 1000 + 5 && ts[199] == 1000 + 204);
}

static void test_history_checks(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    static uint8_t resp[64];
    PacketHeader hdr;

    /* not a member (never joined) and unknown room: NOT_ROOM_MEMBER */
    assert(history_req(f, 20, room, 0) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 2 && hdr.opcode == OP_HISTORY_RESP && hdr.seq == 20);
    assert(rd_u16(resp) == 8);
    assert(history_req(f, 21, 9999, 0) == DISP_OK);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n == 2 && hdr.opcode == OP_HISTORY_RESP && rd_u16(resp) == 8);

    /* payload shorter than room_id + limit: protocol error, close */
    uint8_t shortp[4] = {0, 0, 0, 1};
    assert(send_req(f, OP_HISTORY_REQ, 22, shortp, 4) == DISP_CLOSE);
    n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && hdr.seq == 22 && rd_u16(resp) == 1);
}

static void test_history_requires_login(Fixture *f) {
    static uint8_t resp[64];
    PacketHeader hdr;
    assert(history_req(f, 30, 1, 0) == DISP_OK);
    net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 2);
}

static void test_history_size_cap(Fixture *f) {
    login_as(f, "alice");
    uint32_t room = 0, members = 0;
    assert(create_room_status(f, 10, "lobby", 0, "", &room) == 0);
    assert(join_status(f, 11, room, "", &members) == 0);
    /* 30 maximal messages ~ 123 KB: cannot fit one 64 KB response */
    seed_messages(f, room, 30, DB_MSG_CONTENT_MAX);

    static uint8_t resp[PROTO_MAX_PAYLOAD];
    PacketHeader hdr;
    uint64_t ts[64];
    assert(history_req(f, 20, room, 200) == DISP_OK);
    int n = net_recv_packet(f->cli, &hdr, resp, sizeof(resp));
    assert(n > 0 && n <= (int)PROTO_MAX_PAYLOAD && hdr.opcode == OP_HISTORY_RESP);
    uint32_t count = parse_history(resp, room, ts, NULL, 64);
    /* (65536 - 10) / (2 + 5 + 8 + 2 + 4096) = 15: the NEWEST 15 survive */
    assert(count == 15);
    assert(ts[0] == 1000 + 15 && ts[14] == 1000 + 29);
}

/* --- main --- */

int main(void) {
    Fixture f;

    fixture_setup(&f);
    test_register_ok_and_duplicate(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_register_truncated_payload(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_register_invalid_content(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_login_ok(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_login_wrong_password_records_fail(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_login_blocked_after_five(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_login_unknown_account(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_unauthorized_and_unimplemented(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_total_requests_counts(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_server_info_unauthenticated(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_logout(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_requires_login(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_create(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_list(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_join(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_join_session_full(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_leave(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_room_join_leave_require_login(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_checks(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_pushes_to_room(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_enqueues_for_persistence(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_queue_full(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_without_writer(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_broadcasts(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_broadcast_full(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_msg_send_without_bcast(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_deliver_push(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_history_basic_and_limit(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_history_limit_rules(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_history_checks(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_history_requires_login(&f);
    fixture_teardown(&f);

    fixture_setup(&f);
    test_history_size_cap(&f);
    fixture_teardown(&f);

    printf("test_dispatch: all tests passed\n");
    return 0;
}
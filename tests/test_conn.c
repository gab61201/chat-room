#define _POSIX_C_SOURCE 200809L

#include "conn.h"
#include "net.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* The fake server is the peer end of a socketpair. Responses are queued
 * in the socket buffer before cli_request runs, so no threads are
 * needed; what the client sent is read back afterwards. */

#define SHORT_TIMEOUT_MS 200

static void make_pair(CliConn *c, int *srv, int timeout_ms) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    cli_conn_init_fd(c, fds[0], timeout_ms);
    *srv = fds[1];
    /* never hang the test run if the client sent nothing */
    assert(net_set_timeout(*srv, 1000, 1000) == 0);
}

static void srv_send(int srv, uint16_t op, uint16_t seq,
                     const void *payload, uint32_t len) {
    assert(net_send_packet(srv, op, seq, payload, len) == 0);
}

/* Reads one packet the client sent; returns its payload length. */
static int srv_recv(int srv, PacketHeader *hdr, uint8_t *buf, size_t cap) {
    int n = net_recv_packet(srv, hdr, buf, cap);
    assert(n >= 0);
    return n;
}

/* OP_ERROR_RESP payload: error_code (u16) + message string. */
static void srv_send_error(int srv, uint16_t seq, uint16_t code,
                           const char *msg) {
    uint8_t p[2 + 2 + 256];
    size_t mlen = strlen(msg);
    p[0] = (uint8_t)(code >> 8);
    p[1] = (uint8_t)code;
    p[2] = (uint8_t)(mlen >> 8);
    p[3] = (uint8_t)mlen;
    memcpy(p + 4, msg, mlen);
    srv_send(srv, OP_ERROR_RESP, seq, p, (uint32_t)(4 + mlen));
}

static void test_init_fd_and_close(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    assert(c.fd >= 0);
    assert(c.next_seq == 1);
    assert(c.timeout_ms == SHORT_TIMEOUT_MS);

    cli_close(&c);
    assert(c.fd == -1);
    cli_close(&c); /* second close is harmless */
    assert(c.fd == -1);

    /* peer sees EOF: the fd really was closed */
    uint8_t b;
    assert(recv(srv, &b, 1, 0) == 0);
    close(srv);
}

static void test_request_roundtrip_and_seq(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);

    const uint8_t r1[] = {0xAA, 0xBB};
    const uint8_t r2[] = {0xCC};
    srv_send(srv, OP_REGISTER_RESP, 1, r1, sizeof r1);
    srv_send(srv, OP_LOGIN_RESP, 2, r2, sizeof r2);

    uint8_t resp[64];
    uint32_t rlen = 0;
    const char req1[] = "abc";
    assert(cli_request(&c, OP_REGISTER_REQ, req1, 3, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_OK);
    assert(rlen == 2 && memcmp(resp, r1, 2) == 0);

    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_OK);
    assert(rlen == 1 && resp[0] == 0xCC);

    /* what the client actually sent: opcode, seq 1 then 2, payload */
    PacketHeader h;
    uint8_t buf[64];
    assert(srv_recv(srv, &h, buf, sizeof buf) == 3);
    assert(h.opcode == OP_REGISTER_REQ && h.seq == 1);
    assert(memcmp(buf, "abc", 3) == 0);
    assert(srv_recv(srv, &h, buf, sizeof buf) == 0);
    assert(h.opcode == OP_LOGIN_REQ && h.seq == 2);

    cli_close(&c);
    close(srv);
}

static void test_ping_during_wait_is_answered(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);

    const uint8_t r[] = {0x01};
    srv_send(srv, OP_PING, 0, NULL, 0);
    srv_send(srv, OP_REGISTER_RESP, 1, r, 1);

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_REGISTER_REQ, NULL, 0, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_OK);
    assert(rlen == 1 && resp[0] == 0x01);

    PacketHeader h;
    uint8_t buf[16];
    assert(srv_recv(srv, &h, buf, sizeof buf) == 0);
    assert(h.opcode == OP_REGISTER_REQ);
    assert(srv_recv(srv, &h, buf, sizeof buf) == 0);
    assert(h.opcode == OP_PONG && h.seq == 0);

    cli_close(&c);
    close(srv);
}

static void test_unrelated_packets_are_discarded(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);

    const uint8_t stale[] = {0xEE};
    const uint8_t good[] = {0x42};
    srv_send(srv, OP_MSG_PUSH, 0, stale, 1);         /* push */
    srv_send(srv, OP_REGISTER_RESP, 9, stale, 1);    /* stale seq */
    srv_send(srv, OP_REGISTER_RESP, 1, good, 1);

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_REGISTER_REQ, NULL, 0, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_OK);
    assert(rlen == 1 && resp[0] == 0x42);

    cli_close(&c);
    close(srv);
}

static void test_error_resp_with_request_seq(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);

    srv_send_error(srv, 1, 2, "login required");

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_ROOM_LIST_REQ, NULL, 0, OP_ROOM_LIST_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_SERVER);
    assert(c.last_err_code == 2);
    assert(strcmp(c.last_err_msg, "login required") == 0);

    cli_close(&c);
    close(srv);
}

static void test_error_resp_with_seq_zero(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);

    srv_send_error(srv, 0, 4, "shutting down");

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_SERVER);
    assert(c.last_err_code == 4);
    assert(strcmp(c.last_err_msg, "shutting down") == 0);

    cli_close(&c);
    close(srv);
}

static void test_timeout_when_server_silent(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_TIMEOUT);

    cli_close(&c);
    close(srv);
}

static void test_timeout_not_reset_by_pings(void) {
    /* PINGs keep arriving but never the response: the deadline is for
     * the whole request, so it must still time out. */
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    for (int i = 0; i < 3; ++i) {
        srv_send(srv, OP_PING, 0, NULL, 0);
    }

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_TIMEOUT);

    cli_close(&c);
    close(srv);
}

static void test_closed_when_server_hangs_up(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    assert(shutdown(srv, SHUT_WR) == 0);

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_CLOSED);

    cli_close(&c);
    close(srv);
}

static void test_proto_on_opcode_mismatch(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    srv_send(srv, OP_LOGIN_RESP, 1, NULL, 0); /* right seq, wrong op */

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_REGISTER_REQ, NULL, 0, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_PROTO);

    cli_close(&c);
    close(srv);
}

static void test_proto_on_response_too_big(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    const uint8_t big[4] = {1, 2, 3, 4};
    srv_send(srv, OP_REGISTER_RESP, 1, big, sizeof big);

    uint8_t resp[2];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_REGISTER_REQ, NULL, 0, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_PROTO);

    cli_close(&c);
    close(srv);
}

static void test_seq_wraps_skipping_zero(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    c.next_seq = 0xFFFF;

    srv_send(srv, OP_REGISTER_RESP, 0xFFFF, NULL, 0);
    srv_send(srv, OP_REGISTER_RESP, 1, NULL, 0);

    uint8_t resp[16];
    uint32_t rlen = 0;
    assert(cli_request(&c, OP_REGISTER_REQ, NULL, 0, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_OK);
    assert(cli_request(&c, OP_REGISTER_REQ, NULL, 0, OP_REGISTER_RESP,
                       resp, sizeof resp, &rlen) == CLI_OK);

    PacketHeader h;
    uint8_t buf[16];
    srv_recv(srv, &h, buf, sizeof buf);
    assert(h.seq == 0xFFFF);
    srv_recv(srv, &h, buf, sizeof buf);
    assert(h.seq == 1);

    cli_close(&c);
    close(srv);
}

static void test_request_invalid_args(void) {
    CliConn c;
    int srv;
    make_pair(&c, &srv, SHORT_TIMEOUT_MS);
    uint8_t resp[16];
    uint32_t rlen = 0;

    assert(cli_request(NULL, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_INVALID_ARG);
    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, NULL) == CLI_ERR_INVALID_ARG);
    cli_close(&c);
    /* not connected */
    assert(cli_request(&c, OP_LOGIN_REQ, NULL, 0, OP_LOGIN_RESP,
                       resp, sizeof resp, &rlen) == CLI_ERR_INVALID_ARG);
    close(srv);
}

static uint16_t bound_port(int fd) {
    struct sockaddr_in a;
    socklen_t alen = sizeof a;
    assert(getsockname(fd, (struct sockaddr *)&a, &alen) == 0);
    return ntohs(a.sin_port);
}

static int listen_loopback(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    assert(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    return fd;
}

static void test_connect_success(void) {
    int lfd = listen_loopback();
    assert(listen(lfd, 4) == 0);
    uint16_t port = bound_port(lfd);

    CliConn c;
    assert(cli_connect(&c, "127.0.0.1", port, SHORT_TIMEOUT_MS) == CLI_OK);
    assert(c.fd >= 0 && c.next_seq == 1);
    assert(c.timeout_ms == SHORT_TIMEOUT_MS);

    int afd = accept(lfd, NULL, NULL);
    assert(afd >= 0);

    cli_close(&c);
    close(afd);
    close(lfd);

    /* hostname resolution path */
    lfd = listen_loopback();
    assert(listen(lfd, 4) == 0);
    port = bound_port(lfd);
    assert(cli_connect(&c, "localhost", port, SHORT_TIMEOUT_MS) == CLI_OK);
    cli_close(&c);
    close(lfd);
}

static void test_connect_refused(void) {
    /* bound but not listening: connection is refused */
    int fd = listen_loopback();
    uint16_t port = bound_port(fd);

    CliConn c;
    c.fd = 123;
    assert(cli_connect(&c, "127.0.0.1", port, SHORT_TIMEOUT_MS) ==
           CLI_ERR_CONNECT);
    assert(c.fd == -1);
    close(fd);

    assert(cli_connect(&c, "no-such-host.invalid", 8888, SHORT_TIMEOUT_MS) ==
           CLI_ERR_CONNECT);
    assert(cli_connect(NULL, "127.0.0.1", 8888, SHORT_TIMEOUT_MS) ==
           CLI_ERR_INVALID_ARG);
    assert(cli_connect(&c, NULL, 8888, SHORT_TIMEOUT_MS) ==
           CLI_ERR_INVALID_ARG);
}

int main(void) {
    test_init_fd_and_close();
    test_request_roundtrip_and_seq();
    test_ping_during_wait_is_answered();
    test_unrelated_packets_are_discarded();
    test_error_resp_with_request_seq();
    test_error_resp_with_seq_zero();
    test_timeout_when_server_silent();
    test_timeout_not_reset_by_pings();
    test_closed_when_server_hangs_up();
    test_proto_on_opcode_mismatch();
    test_proto_on_response_too_big();
    test_seq_wraps_skipping_zero();
    test_request_invalid_args();
    test_connect_success();
    test_connect_refused();
    printf("test_conn: all tests passed\n");
    return 0;
}

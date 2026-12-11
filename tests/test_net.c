#define _POSIX_C_SOURCE 200809L

#include "net.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void make_pair(int fds[2]) {
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
    assert(rc == 0);
}

static void test_send_recv_packet_roundtrip(void) {
    int fds[2];
    make_pair(fds);

    const char msg[] = "hello network";
    int rc = net_send_packet(fds[0], OP_MSG_SEND, 7, msg, (uint32_t)strlen(msg));
    assert(rc == NET_OK);

    PacketHeader hdr;
    uint8_t payload[64];
    int len = net_recv_packet(fds[1], &hdr, payload, sizeof(payload));
    assert(len == (int)strlen(msg));
    assert(hdr.magic == PROTO_MAGIC);
    assert(hdr.opcode == OP_MSG_SEND);
    assert(hdr.seq == 7);
    assert(hdr.length == strlen(msg));
    assert(memcmp(payload, msg, strlen(msg)) == 0);

    close(fds[0]);
    close(fds[1]);
}

static void test_empty_payload_and_framing(void) {
    int fds[2];
    make_pair(fds);

    assert(net_send_packet(fds[0], OP_PING, 1, NULL, 0) == NET_OK);
    assert(net_send_packet(fds[0], OP_PONG, 2, NULL, 0) == NET_OK);

    PacketHeader hdr;
    int len1 = net_recv_packet(fds[1], &hdr, NULL, 0);
    assert(len1 == 0);
    assert(hdr.opcode == OP_PING);
    assert(hdr.seq == 1);

    int len2 = net_recv_packet(fds[1], &hdr, NULL, 0);
    assert(len2 == 0);
    assert(hdr.opcode == OP_PONG);
    assert(hdr.seq == 2);

    close(fds[0]);
    close(fds[1]);
}

static void test_partial_writes(void) {
    int fds[2];
    make_pair(fds);

    uint8_t raw[PROTO_HEADER_SIZE + 8];
    int total = proto_encode(raw, sizeof(raw), OP_LOGIN_REQ, 99, "alice123", 8);
    assert(total == (int)(PROTO_HEADER_SIZE + 8));

    /* Send in two separate chunks to simulate TCP segmentation */
    assert(net_send_all(fds[0], raw, 5) == NET_OK);
    assert(net_send_all(fds[0], raw + 5, (size_t)total - 5) == NET_OK);

    PacketHeader hdr;
    uint8_t payload[16];
    int len = net_recv_packet(fds[1], &hdr, payload, sizeof(payload));
    assert(len == 8);
    assert(hdr.opcode == OP_LOGIN_REQ);
    assert(hdr.seq == 99);
    assert(memcmp(payload, "alice123", 8) == 0);

    close(fds[0]);
    close(fds[1]);
}

static void test_eof_and_timeout(void) {
    int fds[2];
    make_pair(fds);

    assert(net_set_timeout(fds[1], 20, 20) == NET_OK);

    PacketHeader hdr;
    uint8_t payload[16];
    assert(net_recv_packet(fds[1], &hdr, payload, sizeof(payload)) == NET_ERR_TIMEOUT);

    close(fds[0]);
    assert(net_recv_packet(fds[1], &hdr, payload, sizeof(payload)) == NET_ERR_EOF);

    close(fds[1]);
}

static void test_bad_magic_and_crc(void) {
    int fds[2];
    make_pair(fds);

    uint8_t raw[PROTO_HEADER_SIZE + 4];
    int total = proto_encode(raw, sizeof(raw), OP_MSG_ACK, 3, "test", 4);
    assert(total > 0);

    /* Corrupt CRC byte */
    raw[total - 1] ^= 0xFFU;
    assert(net_send_all(fds[0], raw, (size_t)total) == NET_OK);

    PacketHeader hdr;
    uint8_t payload[16];
    assert(net_recv_packet(fds[1], &hdr, payload, sizeof(payload)) == PROTO_ERR_BAD_CRC);

    /* Corrupt Magic byte */
    raw[0] = 0x00U;
    assert(net_send_all(fds[0], raw, (size_t)total) == NET_OK);
    assert(net_recv_packet(fds[1], &hdr, payload, sizeof(payload)) == PROTO_ERR_BAD_MAGIC);

    close(fds[0]);
    close(fds[1]);
}

static void test_invalid_args(void) {
    PacketHeader hdr;
    uint8_t buf[16];

    assert(net_set_timeout(-1, 100, 100) == NET_ERR_IO);
    assert(net_send_all(-1, buf, 4) == NET_ERR_IO);
    assert(net_send_all(0, NULL, 4) == NET_ERR_IO);
    assert(net_recv_exact(-1, buf, 4) == NET_ERR_IO);
    assert(net_recv_exact(0, NULL, 4) == NET_ERR_IO);
    assert(net_send_packet(-1, OP_PING, 0, NULL, 0) == NET_ERR_IO);
    assert(net_recv_packet(-1, &hdr, buf, sizeof(buf)) == NET_ERR_IO);

    int fds[2];
    make_pair(fds);
    assert(net_recv_packet(fds[1], NULL, buf, sizeof(buf)) == NET_ERR_IO);
    assert(net_send_packet(fds[0], OP_MSG_SEND, 1, buf, PROTO_MAX_PAYLOAD + 1U) == PROTO_ERR_TOO_LARGE);
    close(fds[0]);
    close(fds[1]);
}

static void test_truncated_payload_eof(void) {
    int fds[2];
    make_pair(fds);

    uint8_t raw[PROTO_HEADER_SIZE + 16];
    uint8_t data[16];
    memset(data, 'A', sizeof(data));
    int total = proto_encode(raw, sizeof(raw), OP_MSG_SEND, 5, data, 16);
    assert(total == (int)(PROTO_HEADER_SIZE + 16));

    /* Send header + only 4 bytes of the 16-byte payload, then close */
    assert(net_send_all(fds[0], raw, PROTO_HEADER_SIZE + 4) == NET_OK);
    close(fds[0]);

    PacketHeader hdr;
    uint8_t out[16];
    assert(net_recv_packet(fds[1], &hdr, out, sizeof(out)) == NET_ERR_EOF);
    close(fds[1]);
}

static void test_recv_buffer_too_small_and_too_large(void) {
    int fds[2];
    make_pair(fds);

    uint8_t data[16];
    memset(data, 'B', sizeof(data));
    assert(net_send_packet(fds[0], OP_MSG_SEND, 6, data, sizeof(data)) == NET_OK);

    PacketHeader hdr;
    uint8_t small_buf[8];
    assert(net_recv_packet(fds[1], &hdr, small_buf, sizeof(small_buf)) == PROTO_ERR_BUF_TOO_SMALL);
    close(fds[0]);
    close(fds[1]);

    make_pair(fds);
    /* Send forged header claiming length = PROTO_MAX_PAYLOAD + 1 */
    uint8_t forged_hdr[PROTO_HEADER_SIZE] = {
        0x43, 0x52,             /* magic */
        0x00, 0x50,             /* opcode */
        0x00, 0x01,             /* seq */
        0x00, 0x01, 0x00, 0x01, /* length = 65537 */
        0x00, 0x00, 0x00, 0x00
    };
    assert(net_send_all(fds[0], forged_hdr, sizeof(forged_hdr)) == NET_OK);

    uint8_t out[16];
    assert(net_recv_packet(fds[1], &hdr, out, sizeof(out)) == PROTO_ERR_TOO_LARGE);

    close(fds[0]);
    close(fds[1]);
}

static void test_max_payload_over_socket(void) {
    int fds[2];
    make_pair(fds);

    int buf_sz = 131072;
    (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

    uint8_t max_in[PROTO_MAX_PAYLOAD];
    for (size_t i = 0; i < PROTO_MAX_PAYLOAD; ++i) {
        max_in[i] = (uint8_t)((i * 7U) & 0xFFU);
    }

    assert(net_send_packet(fds[0], OP_HISTORY_RESP, 100,
                           max_in, PROTO_MAX_PAYLOAD) == NET_OK);

    PacketHeader hdr;
    uint8_t max_out[PROTO_MAX_PAYLOAD];
    int len = net_recv_packet(fds[1], &hdr, max_out, sizeof(max_out));
    assert(len == (int)PROTO_MAX_PAYLOAD);
    assert(hdr.opcode == OP_HISTORY_RESP);
    assert(hdr.seq == 100);
    assert(memcmp(max_out, max_in, PROTO_MAX_PAYLOAD) == 0);

    close(fds[0]);
    close(fds[1]);
}

int main(void) {
    test_send_recv_packet_roundtrip();
    test_empty_payload_and_framing();
    test_partial_writes();
    test_eof_and_timeout();
    test_bad_magic_and_crc();
    test_invalid_args();
    test_truncated_payload_eof();
    test_recv_buffer_too_small_and_too_large();
    test_max_payload_over_socket();
    printf("All net tests passed.\n");
    return 0;
}

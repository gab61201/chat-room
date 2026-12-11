#include "protocol.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_encode_and_decode_packet(void) {
    uint8_t wire[64];
    const char *msg = "hi";
    int encoded = proto_encode(wire, sizeof(wire), OP_MSG_SEND, 7, msg, 2);
    assert(encoded == 16);

    /* Expected network-byte-order header fields (bytes 0..9) + payload (14..15) */
    const uint8_t expected_prefix[10] = {
        0x43, 0x52,            /* magic: 0x4352 */
        0x00, 0x50,            /* opcode: OP_MSG_SEND (0x0050) */
        0x00, 0x07,            /* seq: 7 */
        0x00, 0x00, 0x00, 0x02 /* length: 2 */
    };
    assert(memcmp(wire, expected_prefix, sizeof(expected_prefix)) == 0);
    assert(wire[14] == 'h' && wire[15] == 'i');

    PacketHeader hdr;
    uint8_t out_payload[64];
    int decoded = proto_decode(wire, (size_t)encoded, &hdr, out_payload, sizeof(out_payload));
    assert(decoded == 2);
    assert(hdr.magic == PROTO_MAGIC);
    assert(hdr.opcode == OP_MSG_SEND);
    assert(hdr.seq == 7);
    assert(hdr.length == 2);
    assert(memcmp(out_payload, "hi", 2) == 0);
}

static void test_empty_and_max_payload(void) {
    uint8_t wire[PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD];
    uint8_t out_payload[PROTO_MAX_PAYLOAD];
    PacketHeader hdr;

    /* Empty payload */
    int encoded = proto_encode(wire, sizeof(wire), OP_PING, 1, NULL, 0);
    assert(encoded == (int)PROTO_HEADER_SIZE);

    int decoded = proto_decode(wire, (size_t)encoded, &hdr, NULL, 0);
    assert(decoded == 0);
    assert(hdr.opcode == OP_PING);
    assert(hdr.seq == 1);
    assert(hdr.length == 0);

    /* Max payload (64 KB) */
    uint8_t max_in[PROTO_MAX_PAYLOAD];
    for (size_t i = 0; i < PROTO_MAX_PAYLOAD; ++i) {
        max_in[i] = (uint8_t)(i & 0xFFU);
    }

    encoded = proto_encode(wire, sizeof(wire), OP_HISTORY_RESP, 42,
                           max_in, PROTO_MAX_PAYLOAD);
    assert(encoded == (int)(PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD));

    decoded = proto_decode(wire, (size_t)encoded, &hdr,
                           out_payload, sizeof(out_payload));
    assert(decoded == (int)PROTO_MAX_PAYLOAD);
    assert(hdr.opcode == OP_HISTORY_RESP);
    assert(hdr.seq == 42);
    assert(memcmp(out_payload, max_in, PROTO_MAX_PAYLOAD) == 0);
}

static void test_encode_errors(void) {
    uint8_t wire[64];
    const char *msg = "abc";

    assert(proto_encode(NULL, sizeof(wire), OP_PING, 0, NULL, 0) == PROTO_ERR_INVALID_ARG);
    assert(proto_encode(wire, sizeof(wire), OP_MSG_SEND, 0, NULL, 3) == PROTO_ERR_INVALID_ARG);
    assert(proto_encode(wire, sizeof(wire), OP_MSG_SEND, 0, msg, PROTO_MAX_PAYLOAD + 1U) == PROTO_ERR_TOO_LARGE);
    assert(proto_encode(wire, PROTO_HEADER_SIZE + 2, OP_MSG_SEND, 0, msg, 3) == PROTO_ERR_BUF_TOO_SMALL);
}

static void test_decode_errors(void) {
    uint8_t wire[64];
    uint8_t out_payload[64];
    PacketHeader hdr;
    const char *msg = "hello";

    int encoded = proto_encode(wire, sizeof(wire), OP_LOGIN_REQ, 9, msg, 5);
    assert(encoded == (int)(PROTO_HEADER_SIZE + 5));

    assert(proto_decode(NULL, (size_t)encoded, &hdr, out_payload, sizeof(out_payload)) == PROTO_ERR_INVALID_ARG);
    assert(proto_decode(wire, (size_t)encoded, NULL, out_payload, sizeof(out_payload)) == PROTO_ERR_INVALID_ARG);

    /* Truncated header and truncated payload */
    assert(proto_decode(wire, PROTO_HEADER_SIZE - 1, &hdr, out_payload, sizeof(out_payload)) == PROTO_ERR_TRUNCATED);
    assert(proto_decode(wire, (size_t)encoded - 1, &hdr, out_payload, sizeof(out_payload)) == PROTO_ERR_TRUNCATED);

    /* Output buffer too small */
    assert(proto_decode(wire, (size_t)encoded, &hdr, out_payload, 4) == PROTO_ERR_BUF_TOO_SMALL);
    assert(proto_decode(wire, (size_t)encoded, &hdr, NULL, 64) == PROTO_ERR_BUF_TOO_SMALL);

    /* Corrupted CRC */
    uint8_t bad_crc[64];
    memcpy(bad_crc, wire, (size_t)encoded);
    bad_crc[encoded - 1] ^= 0x01U;
    assert(proto_decode(bad_crc, (size_t)encoded, &hdr, out_payload, sizeof(out_payload)) == PROTO_ERR_BAD_CRC);

    /* Corrupted Magic */
    uint8_t bad_magic[64];
    memcpy(bad_magic, wire, (size_t)encoded);
    bad_magic[0] = 0x00U;
    assert(proto_decode(bad_magic, (size_t)encoded, &hdr, out_payload, sizeof(out_payload)) == PROTO_ERR_BAD_MAGIC);

    /* Length > PROTO_MAX_PAYLOAD in header */
    uint8_t too_large[PROTO_HEADER_SIZE];
    memcpy(too_large, wire, PROTO_HEADER_SIZE);
    too_large[6] = 0x00U;
    too_large[7] = 0x01U;
    too_large[8] = 0x00U;
    too_large[9] = 0x01U; /* 65537 */
    assert(proto_decode(too_large, sizeof(too_large), &hdr, out_payload, sizeof(out_payload)) == PROTO_ERR_TOO_LARGE);
}

int main(void) {
    test_encode_and_decode_packet();
    test_empty_and_max_payload();
    test_encode_errors();
    test_decode_errors();
    printf("All protocol tests passed.\n");
    return 0;
}

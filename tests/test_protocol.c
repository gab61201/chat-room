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

int main(void) {
    test_encode_and_decode_packet();
    printf("All protocol tests passed.\n");
    return 0;
}

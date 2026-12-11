#ifndef CHAT_PROTOCOL_H
#define CHAT_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define PROTO_MAGIC       0x4352U /* "CR" */
#define PROTO_HEADER_SIZE 14U
#define PROTO_MAX_PAYLOAD (64U * 1024U)

typedef enum {
    PROTO_OK                = 0,
    PROTO_ERR_INVALID_ARG   = -1,
    PROTO_ERR_BUF_TOO_SMALL = -2,
    PROTO_ERR_BAD_MAGIC     = -3,
    PROTO_ERR_BAD_CRC       = -4,
    PROTO_ERR_TRUNCATED     = -5,
    PROTO_ERR_TOO_LARGE     = -6
} ProtoError;

/* Direction convention: only server-initiated packets travel S->C; every
 * other opcode is Client-initiated (C->S) with a server response (S->C).
 * Heartbeat is server-driven so the server owns session teardown (see
 * docs/packet.md 4.2.1). Server-initiated packets carry seq = 0;
 * responders echo the requester's seq. */
typedef enum {
    OP_PING             = 0x0001, /* S->C: server liveness probe, empty payload */
    OP_PONG             = 0x0002, /* C->S: reply to OP_PING, empty payload */
    OP_SERVER_INFO_REQ  = 0x0010,
    OP_SERVER_INFO_RESP = 0x0011,
    OP_REGISTER_REQ     = 0x0020,
    OP_REGISTER_RESP    = 0x0021,
    OP_LOGIN_REQ        = 0x0030,
    OP_LOGIN_RESP       = 0x0031,
    OP_LOGOUT           = 0x0032,
    OP_ROOM_LIST_REQ    = 0x0040,
    OP_ROOM_LIST_RESP   = 0x0041,
    OP_ROOM_CREATE_REQ  = 0x0042,
    OP_ROOM_CREATE_RESP = 0x0043,
    OP_ROOM_JOIN_REQ    = 0x0044,
    OP_ROOM_JOIN_RESP   = 0x0045,
    OP_ROOM_LEAVE       = 0x0046,
    OP_MSG_SEND         = 0x0050,
    OP_MSG_ACK          = 0x0051,
    OP_MSG_PUSH         = 0x0052,
    OP_HISTORY_REQ      = 0x0054,
    OP_HISTORY_RESP     = 0x0055,
    OP_ERROR_RESP       = 0x00FF
} ProtoOpCode;

typedef struct {
    uint16_t magic;
    uint16_t opcode;
    uint16_t seq;
    uint32_t length;
    uint32_t crc32;
} PacketHeader;

/* Encodes header (network byte order) + payload into out_buf.
 * Returns total encoded bytes (>= PROTO_HEADER_SIZE) or negative ProtoError. */
int proto_encode(uint8_t *out_buf, size_t out_cap,
                 uint16_t opcode, uint16_t seq,
                 const void *payload, uint32_t payload_len);

/* Decodes a packet from in_buf into out_hdr (host byte order) and out_payload.
 * Returns payload length (>= 0) or negative ProtoError. */
int proto_decode(const uint8_t *in_buf, size_t in_len,
                 PacketHeader *out_hdr, uint8_t *out_payload, size_t out_cap);

#endif /* CHAT_PROTOCOL_H */

#include "protocol.h"

#include <string.h>

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
    return ~crc32_update(0xFFFFFFFFU, data, len);
}

static void write_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

int proto_encode(uint8_t *out_buf, size_t out_cap,
                 uint16_t opcode, uint16_t seq,
                 const void *payload, uint32_t payload_len) {
    if (!out_buf) {
        return PROTO_ERR_INVALID_ARG;
    }
    if (payload_len > 0 && !payload) {
        return PROTO_ERR_INVALID_ARG;
    }
    if (payload_len > PROTO_MAX_PAYLOAD) {
        return PROTO_ERR_TOO_LARGE;
    }

    size_t total = (size_t)PROTO_HEADER_SIZE + (size_t)payload_len;
    if (out_cap < total) {
        return PROTO_ERR_BUF_TOO_SMALL;
    }

    write_be16(out_buf + 0, PROTO_MAGIC);
    write_be16(out_buf + 2, opcode);
    write_be16(out_buf + 4, seq);
    write_be32(out_buf + 6, payload_len);
    write_be32(out_buf + 10, 0U); /* CRC field zeroed during computation */

    if (payload_len > 0) {
        memcpy(out_buf + PROTO_HEADER_SIZE, payload, payload_len);
    }

    uint32_t crc = crc32_ieee(out_buf, total);
    write_be32(out_buf + 10, crc);

    return (int)total;
}

int proto_decode(const uint8_t *in_buf, size_t in_len,
                 PacketHeader *out_hdr, uint8_t *out_payload, size_t out_cap) {
    if (!in_buf || !out_hdr) {
        return PROTO_ERR_INVALID_ARG;
    }
    if (in_len < PROTO_HEADER_SIZE) {
        return PROTO_ERR_TRUNCATED;
    }

    uint16_t magic = read_be16(in_buf + 0);
    if (magic != PROTO_MAGIC) {
        return PROTO_ERR_BAD_MAGIC;
    }

    uint32_t payload_len = read_be32(in_buf + 6);
    if (payload_len > PROTO_MAX_PAYLOAD) {
        return PROTO_ERR_TOO_LARGE;
    }
    if (in_len < (size_t)PROTO_HEADER_SIZE + (size_t)payload_len) {
        return PROTO_ERR_TRUNCATED;
    }
    if (payload_len > 0 && (!out_payload || out_cap < payload_len)) {
        return PROTO_ERR_BUF_TOO_SMALL;
    }

    uint32_t expected_crc = read_be32(in_buf + 10);
    uint8_t zero_crc[4] = {0, 0, 0, 0};

    /* Compute CRC over header[0..9], zeroed[10..13], and payload */
    uint32_t crc = 0xFFFFFFFFU;
    crc = crc32_update(crc, in_buf, 10);
    crc = crc32_update(crc, zero_crc, 4);
    crc = crc32_update(crc, in_buf + PROTO_HEADER_SIZE, payload_len);
    crc = ~crc;

    if (crc != expected_crc) {
        return PROTO_ERR_BAD_CRC;
    }

    out_hdr->magic   = magic;
    out_hdr->opcode  = read_be16(in_buf + 2);
    out_hdr->seq     = read_be16(in_buf + 4);
    out_hdr->length  = payload_len;
    out_hdr->crc32   = expected_crc;

    if (payload_len > 0) {
        memcpy(out_payload, in_buf + PROTO_HEADER_SIZE, payload_len);
    }

    return (int)payload_len;
}

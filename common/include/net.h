#ifndef CHAT_NET_H
#define CHAT_NET_H

#include "protocol.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    NET_OK          = 0,
    NET_ERR_IO      = -100,
    NET_ERR_EOF     = -101,
    NET_ERR_TIMEOUT = -102
} NetError;

/* Configures SO_RCVTIMEO and/or SO_SNDTIMEO on fd (values <= 0 are skipped).
 * Returns 0 on success or NET_ERR_IO on failure. */
int net_set_timeout(int fd, int rcv_ms, int snd_ms);

/* Sends all len bytes from buf over fd, retrying on EINTR.
 * Returns 0 on success, NET_ERR_TIMEOUT on timeout, or NET_ERR_IO on error. */
int net_send_all(int fd, const void *buf, size_t len);

/* Receives exactly len bytes into buf from fd, retrying on EINTR.
 * Returns 0 on success, NET_ERR_EOF on peer close, NET_ERR_TIMEOUT on timeout,
 * or NET_ERR_IO on error. */
int net_recv_exact(int fd, void *buf, size_t len);

/* Encodes and sends a complete protocol packet over fd.
 * Returns 0 on success, negative ProtoError on encode failure,
 * or negative NetError on send failure. */
int net_send_packet(int fd, uint16_t opcode, uint16_t seq,
                    const void *payload, uint32_t payload_len);

/* Receives and validates one complete protocol packet from fd.
 * Returns payload length (>= 0) on success, or negative ProtoError/NetError. */
int net_recv_packet(int fd, PacketHeader *out_hdr,
                    uint8_t *out_payload, size_t out_cap);

#endif /* CHAT_NET_H */

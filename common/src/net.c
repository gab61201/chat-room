#define _POSIX_C_SOURCE 200809L

#include "net.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int map_errno(int err) {
    if (err == EAGAIN || err == EWOULDBLOCK) {
        return NET_ERR_TIMEOUT;
    }
    return NET_ERR_IO;
}

static struct timeval ms_to_timeval(int ms) {
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (suseconds_t)(ms % 1000) * 1000;
    return tv;
}

int net_set_timeout(int fd, int rcv_ms, int snd_ms) {
    if (fd < 0) {
        return NET_ERR_IO;
    }
    if (rcv_ms > 0) {
        struct timeval tv = ms_to_timeval(rcv_ms);
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
            return NET_ERR_IO;
        }
    }
    if (snd_ms > 0) {
        struct timeval tv = ms_to_timeval(snd_ms);
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
            return NET_ERR_IO;
        }
    }
    return NET_OK;
}

int net_send_all(int fd, const void *buf, size_t len) {
    if (fd < 0 || (len > 0 && !buf)) {
        return NET_ERR_IO;
    }

    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return map_errno(errno);
        }
        if (n == 0) {
            return NET_ERR_IO;
        }
        sent += (size_t)n;
    }
    return NET_OK;
}

int net_recv_exact(int fd, void *buf, size_t len) {
    if (fd < 0 || (len > 0 && !buf)) {
        return NET_ERR_IO;
    }

    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;

    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return map_errno(errno);
        }
        if (n == 0) {
            return NET_ERR_EOF;
        }
        got += (size_t)n;
    }
    return NET_OK;
}

int net_send_packet(int fd, uint16_t opcode, uint16_t seq,
                    const void *payload, uint32_t payload_len) {
    if (fd < 0) {
        return NET_ERR_IO;
    }

    uint8_t pkt_buf[PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD];
    int total = proto_encode(pkt_buf, sizeof(pkt_buf),
                             opcode, seq, payload, payload_len);
    if (total < 0) {
        return total;
    }

    return net_send_all(fd, pkt_buf, (size_t)total);
}

int net_recv_packet(int fd, PacketHeader *out_hdr,
                    uint8_t *out_payload, size_t out_cap) {
    if (fd < 0 || !out_hdr) {
        return NET_ERR_IO;
    }

    uint8_t pkt_buf[PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD];
    int rc = net_recv_exact(fd, pkt_buf, PROTO_HEADER_SIZE);
    if (rc < 0) {
        return rc;
    }

    uint16_t magic = read_be16(pkt_buf + 0);
    if (magic != PROTO_MAGIC) {
        return PROTO_ERR_BAD_MAGIC;
    }

    uint32_t payload_len = read_be32(pkt_buf + 6);
    if (payload_len > PROTO_MAX_PAYLOAD) {
        return PROTO_ERR_TOO_LARGE;
    }
    if (payload_len > 0 && (!out_payload || out_cap < payload_len)) {
        return PROTO_ERR_BUF_TOO_SMALL;
    }

    if (payload_len > 0) {
        rc = net_recv_exact(fd, pkt_buf + PROTO_HEADER_SIZE, payload_len);
        if (rc < 0) {
            return rc;
        }
    }

    return proto_decode(pkt_buf, (size_t)PROTO_HEADER_SIZE + payload_len,
                        out_hdr, out_payload, out_cap);
}

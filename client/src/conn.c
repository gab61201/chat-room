#define _POSIX_C_SOURCE 200809L

#include "conn.h"
#include "conn_internal.h"

#include "net.h"
#include "payload.h"

#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void reset_conn(CliConn *c, int fd, int timeout_ms) {
    c->fd = fd;
    c->next_seq = 1;
    c->timeout_ms = timeout_ms;
    c->last_err_code = 0;
    c->last_err_msg[0] = '\0';
}

/* --- connection lifecycle --- */

void cli_conn_init_fd(CliConn *c, int fd, int timeout_ms) {
    if (c == NULL) {
        return;
    }
    reset_conn(c, fd, timeout_ms);
}

void cli_close(CliConn *c) {
    if (c == NULL || c->fd < 0) {
        return;
    }
    close(c->fd);
    c->fd = -1;
}

/* Blocking connect bounded by SO_SNDTIMEO (Linux applies it to
 * connect(2)). Returns the connected fd or -1. */
static int connect_one(const struct addrinfo *ai, int timeout_ms) {
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) {
        return -1;
    }
    if (timeout_ms > 0 && net_set_timeout(fd, 0, timeout_ms) != NET_OK) {
        close(fd);
        return -1;
    }
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
        close(fd);
        return -1;
    }
    /* clear the connect bound; cli_request sets its own receive limit */
    struct timeval zero = {0, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &zero, sizeof zero);
    return fd;
}

int cli_connect(CliConn *c, const char *host, uint16_t port, int timeout_ms) {
    if (c == NULL || host == NULL) {
        return CLI_ERR_INVALID_ARG;
    }
    reset_conn(c, -1, timeout_ms);

    char port_str[8];
    snprintf(port_str, sizeof port_str, "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        return CLI_ERR_CONNECT;
    }
    int fd = -1;
    for (const struct addrinfo *ai = res; ai != NULL && fd < 0;
         ai = ai->ai_next) {
        fd = connect_one(ai, timeout_ms);
    }
    freeaddrinfo(res);
    if (fd < 0) {
        return CLI_ERR_CONNECT;
    }
    c->fd = fd;
    return CLI_OK;
}

/* --- request / response --- */

uint16_t cli_take_seq(CliConn *c) {
    if (c->next_seq == 0) {
        c->next_seq = 1;
    }
    uint16_t seq = c->next_seq++;
    if (c->next_seq == 0) {
        c->next_seq = 1; /* seq 0 is reserved for server-initiated packets */
    }
    return seq;
}

int cli_map_net_error(int rc) {
    switch (rc) {
    case NET_ERR_TIMEOUT:
        return CLI_ERR_TIMEOUT;
    case NET_ERR_EOF:
        return CLI_ERR_CLOSED;
    case NET_ERR_IO:
        return CLI_ERR_IO;
    default:
        return CLI_ERR_PROTO; /* ProtoError: bad magic / CRC / size */
    }
}

/* Records an OP_ERROR_RESP (error_code u16 + message string). A malformed
 * body still counts as a server error, with whatever could be parsed. */
void cli_record_server_error(CliConn *c, const uint8_t *p, uint32_t len) {
    PlReader r;
    pl_reader_init(&r, p, len);
    c->last_err_code = 0;
    c->last_err_msg[0] = '\0';
    if (pl_get_u16(&r, &c->last_err_code) != PL_OK) {
        return;
    }
    if (pl_get_str_copy(&r, c->last_err_msg, sizeof c->last_err_msg) !=
        PL_OK) {
        c->last_err_msg[0] = '\0';
    }
}

int cli_request(CliConn *c,
                uint16_t req_op, const void *req, uint32_t req_len,
                uint16_t resp_op,
                uint8_t *resp, size_t resp_cap, uint32_t *resp_len) {
    if (c == NULL || c->fd < 0 || resp_len == NULL ||
        (req == NULL && req_len > 0) || (resp == NULL && resp_cap > 0)) {
        return CLI_ERR_INVALID_ARG;
    }

    uint16_t seq = cli_take_seq(c);
    int rc = net_send_packet(c->fd, req_op, seq, req, req_len);
    if (rc < 0) {
        return cli_map_net_error(rc);
    }

    /* Full-size buffer: a packet is always read whole so the stream
     * stays aligned even when it is then rejected. */
    uint8_t buf[PROTO_MAX_PAYLOAD];
    int64_t deadline = now_ms() + c->timeout_ms;

    for (;;) {
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0) {
            return CLI_ERR_TIMEOUT;
        }
        if (net_set_timeout(c->fd, (int)remaining, 0) != NET_OK) {
            return CLI_ERR_IO;
        }

        PacketHeader hdr;
        int n = net_recv_packet(c->fd, &hdr, buf, sizeof buf);
        if (n < 0) {
            return cli_map_net_error(n);
        }

        if (hdr.opcode == OP_PING) {
            rc = net_send_packet(c->fd, OP_PONG, 0, NULL, 0);
            if (rc < 0) {
                return cli_map_net_error(rc);
            }
            continue;
        }
        if (hdr.opcode == OP_ERROR_RESP && (hdr.seq == seq || hdr.seq == 0)) {
            cli_record_server_error(c, buf, (uint32_t)n);
            return CLI_ERR_SERVER;
        }
        if (hdr.seq != seq) {
            continue; /* push or stale response */
        }
        if (hdr.opcode != resp_op || (size_t)n > resp_cap) {
            return CLI_ERR_PROTO;
        }
        if (n > 0) {
            memcpy(resp, buf, (size_t)n);
        }
        *resp_len = (uint32_t)n;
        return CLI_OK;
    }
}

/* --- typed wrappers --- */

/* A field is valid when present and 1..max bytes long (packet.md §4.3). */
static int field_ok(const char *s, size_t max) {
    if (s == NULL) {
        return 0;
    }
    size_t n = strnlen(s, max + 1);
    return n >= 1 && n <= max;
}

/* Upper bound for the small fixed responses handled here
 * (status + user_id + username, or server info). */
#define SMALL_RESP_CAP (2 + 4 + 2 + CLI_USERNAME_MAX)

int cli_register(CliConn *c, const char *account, const char *password,
                 const char *username, uint32_t *out_user_id) {
    if (c == NULL || c->fd < 0 || out_user_id == NULL ||
        !field_ok(account, CLI_ACCOUNT_MAX) ||
        !field_ok(password, CLI_PASSWORD_MAX) ||
        !field_ok(username, CLI_USERNAME_MAX)) {
        return CLI_ERR_INVALID_ARG;
    }

    uint8_t req[3 * 2 + CLI_ACCOUNT_MAX + CLI_PASSWORD_MAX + CLI_USERNAME_MAX];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_str(&w, account, strlen(account));
    pl_put_str(&w, password, strlen(password));
    pl_put_str(&w, username, strlen(username));

    uint8_t resp[SMALL_RESP_CAP];
    uint32_t rlen = 0;
    int rc = cli_request(c, OP_REGISTER_REQ, req, (uint32_t)w.len,
                         OP_REGISTER_RESP, resp, sizeof resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }

    PlReader r;
    pl_reader_init(&r, resp, rlen);
    uint16_t status;
    if (pl_get_u16(&r, &status) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    if (status != 0) {
        return status;
    }
    uint32_t uid;
    if (pl_get_u32(&r, &uid) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    *out_user_id = uid;
    return 0;
}

int cli_login(CliConn *c, const char *account, const char *password,
              uint32_t *out_user_id, char *out_username, size_t username_cap) {
    if (c == NULL || c->fd < 0 || out_user_id == NULL ||
        out_username == NULL || username_cap < CLI_USERNAME_MAX + 1 ||
        !field_ok(account, CLI_ACCOUNT_MAX) ||
        !field_ok(password, CLI_PASSWORD_MAX)) {
        return CLI_ERR_INVALID_ARG;
    }

    uint8_t req[2 * 2 + CLI_ACCOUNT_MAX + CLI_PASSWORD_MAX];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_str(&w, account, strlen(account));
    pl_put_str(&w, password, strlen(password));

    uint8_t resp[SMALL_RESP_CAP];
    uint32_t rlen = 0;
    int rc = cli_request(c, OP_LOGIN_REQ, req, (uint32_t)w.len,
                         OP_LOGIN_RESP, resp, sizeof resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }

    PlReader r;
    pl_reader_init(&r, resp, rlen);
    uint16_t status;
    if (pl_get_u16(&r, &status) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    if (status != 0) {
        return status;
    }
    /* parse into locals first so outputs stay untouched on failure */
    uint32_t uid;
    char name[CLI_USERNAME_MAX + 1];
    if (pl_get_u32(&r, &uid) != PL_OK ||
        pl_get_str_copy(&r, name, sizeof name) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    *out_user_id = uid;
    memcpy(out_username, name, strlen(name) + 1);
    return 0;
}

int cli_server_info(CliConn *c, CliServerInfo *out) {
    if (c == NULL || c->fd < 0 || out == NULL) {
        return CLI_ERR_INVALID_ARG;
    }

    uint8_t resp[SMALL_RESP_CAP];
    uint32_t rlen = 0;
    int rc = cli_request(c, OP_SERVER_INFO_REQ, NULL, 0,
                         OP_SERVER_INFO_RESP, resp, sizeof resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }

    PlReader r;
    pl_reader_init(&r, resp, rlen);
    CliServerInfo info;
    if (pl_get_u32(&r, &info.online_users) != PL_OK ||
        pl_get_u32(&r, &info.total_rooms) != PL_OK ||
        pl_get_u64(&r, &info.total_requests) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    *out = info;
    return CLI_OK;
}

int cli_logout(CliConn *c) {
    if (c == NULL || c->fd < 0) {
        return CLI_ERR_INVALID_ARG;
    }
    /* The server answers OP_LOGOUT by hanging up (packet.md §4.3). */
    int rc = net_send_packet(c->fd, OP_LOGOUT, cli_take_seq(c), NULL, 0);
    cli_close(c);
    return rc < 0 ? cli_map_net_error(rc) : CLI_OK;
}

/* --- user-facing texts --- */

const char *cli_status_text(int status) {
    switch (status) {
    case 1:  return "Invalid account or password";
    case 2:  return "Account already exists";
    case 3:  return "Account temporarily locked due to too many failed logins; please try again later";
    case 4:  return "Room name already exists";
    case 5:  return "Room does not exist";
    case 6:  return "This is a private room; password required";
    case 7:  return "Incorrect room password";
    case 8:  return "You are not in this room";
    case 9:  return "Invalid input format";
    case 10: return "Internal server error";
    default: return NULL;
    }
}

const char *cli_error_text(int rc) {
    switch (rc) {
    case CLI_ERR_INVALID_ARG: return "Invalid argument";
    case CLI_ERR_CONNECT:     return "Unable to connect to server";
    case CLI_ERR_TIMEOUT:     return "Timed out waiting for server response";
    case CLI_ERR_CLOSED:      return "Server closed the connection";
    case CLI_ERR_PROTO:       return "Received malformed server response";
    case CLI_ERR_SERVER:      return "Server error";
    case CLI_ERR_IO:          return "Network error";
    default:                  return NULL;
    }
}

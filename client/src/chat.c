#define _POSIX_C_SOURCE 200809L

#include "chat.h"

#include "payload.h"
#include "protocol.h"

#include <stdlib.h>
#include <string.h>

/* --- helpers --- */

/* Length of s within [min, max]; NULL counts as "". Returns -1 if out of
 * range. */
static long field_len(const char *s, size_t min, size_t max) {
    size_t n = (s == NULL) ? 0 : strnlen(s, max + 1);
    return (n < min || n > max) ? -1 : (long)n;
}

/* Sends the request in w and waits for resp_op. On CLI_OK *resp is a
 * heap buffer (PROTO_MAX_PAYLOAD) the caller frees. */
static int request(CliLink *l, uint16_t req_op, const PlWriter *w,
                   uint16_t resp_op, uint8_t **resp, uint32_t *rlen) {
    uint8_t *buf = malloc(PROTO_MAX_PAYLOAD);
    if (buf == NULL) {
        return CLI_ERR_IO;
    }
    int rc = cli_link_request(l, req_op, w->buf, (uint32_t)w->len, resp_op,
                              buf, PROTO_MAX_PAYLOAD, rlen);
    if (rc != CLI_OK) {
        free(buf);
        return rc;
    }
    *resp = buf;
    return CLI_OK;
}

/* Reads the leading status. Returns it (>= 0) or CLI_ERR_PROTO. */
static int read_status(PlReader *r) {
    uint16_t status;
    return pl_get_u16(r, &status) == PL_OK ? status : CLI_ERR_PROTO;
}

/* Reads one message body (sender, ts, content) into m. */
static int read_message(PlReader *r, CliMessage *m) {
    if (pl_get_str_copy(r, m->sender, sizeof m->sender) != PL_OK ||
        pl_get_u64(r, &m->ts_ms) != PL_OK ||
        pl_get_str_copy(r, m->content, sizeof m->content) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    return CLI_OK;
}

/* --- rooms --- */

int cli_room_list(CliLink *l, const char *keyword,
                  CliRoom *out, size_t cap, size_t *count) {
    long kn = field_len(keyword, 0, CLI_KEYWORD_MAX);
    if (l == NULL || count == NULL || kn < 0 || (out == NULL && cap > 0)) {
        return CLI_ERR_INVALID_ARG;
    }
    uint8_t req[2 + CLI_KEYWORD_MAX];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_str(&w, keyword, (size_t)kn);

    uint8_t *resp;
    uint32_t rlen;
    int rc = request(l, OP_ROOM_LIST_REQ, &w, OP_ROOM_LIST_RESP, &resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }
    PlReader r;
    pl_reader_init(&r, resp, rlen);
    rc = read_status(&r);
    uint32_t total;
    if (rc == 0 && pl_get_u32(&r, &total) != PL_OK) {
        rc = CLI_ERR_PROTO;
    }
    size_t n = 0;
    for (; rc == 0 && n < total && n < cap; ++n) {
        CliRoom room;
        if (pl_get_u32(&r, &room.room_id) != PL_OK ||
            pl_get_str_copy(&r, room.name, sizeof room.name) != PL_OK ||
            pl_get_u32(&r, &room.member_count) != PL_OK ||
            pl_get_u8(&r, &room.is_private) != PL_OK) {
            rc = CLI_ERR_PROTO;
            break;
        }
        out[n] = room;
    }
    if (rc == 0) {
        *count = n;
    }
    free(resp);
    return rc;
}

int cli_room_create(CliLink *l, const char *name, int is_private,
                    const char *password, uint32_t *room_id) {
    long nn = field_len(name, 1, CLI_ROOM_NAME_MAX);
    /* private rooms need a password; public rooms must not have one */
    long pn = is_private ? field_len(password, 1, CLI_ROOM_PASS_MAX)
                         : field_len(password, 0, 0);
    if (l == NULL || room_id == NULL || nn < 0 || pn < 0) {
        return CLI_ERR_INVALID_ARG;
    }
    uint8_t req[2 + CLI_ROOM_NAME_MAX + 1 + 2 + CLI_ROOM_PASS_MAX];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_str(&w, name, (size_t)nn);
    pl_put_u8(&w, is_private ? 1 : 0);
    pl_put_str(&w, password, (size_t)pn);

    uint8_t *resp;
    uint32_t rlen;
    int rc = request(l, OP_ROOM_CREATE_REQ, &w, OP_ROOM_CREATE_RESP, &resp,
                     &rlen);
    if (rc != CLI_OK) {
        return rc;
    }
    PlReader r;
    pl_reader_init(&r, resp, rlen);
    rc = read_status(&r);
    uint32_t id;
    if (rc == 0) {
        if (pl_get_u32(&r, &id) == PL_OK) {
            *room_id = id;
        } else {
            rc = CLI_ERR_PROTO;
        }
    }
    free(resp);
    return rc;
}

int cli_room_join(CliLink *l, uint32_t room_id, const char *password,
                  uint32_t *member_count) {
    long pn = field_len(password, 0, CLI_ROOM_PASS_MAX);
    if (l == NULL || member_count == NULL || room_id == 0 || pn < 0) {
        return CLI_ERR_INVALID_ARG;
    }
    uint8_t req[4 + 2 + CLI_ROOM_PASS_MAX];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_u32(&w, room_id);
    pl_put_str(&w, password, (size_t)pn);

    uint8_t *resp;
    uint32_t rlen;
    int rc = request(l, OP_ROOM_JOIN_REQ, &w, OP_ROOM_JOIN_RESP, &resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }
    PlReader r;
    pl_reader_init(&r, resp, rlen);
    rc = read_status(&r);
    uint32_t members;
    if (rc == 0) {
        if (pl_get_u32(&r, &members) == PL_OK) {
            *member_count = members;
        } else {
            rc = CLI_ERR_PROTO;
        }
    }
    free(resp);
    return rc;
}

int cli_room_leave(CliLink *l, uint32_t room_id) {
    if (l == NULL || room_id == 0) {
        return CLI_ERR_INVALID_ARG;
    }
    uint8_t req[4];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_u32(&w, room_id);
    return cli_link_send(l, OP_ROOM_LEAVE, req, (uint32_t)w.len);
}

/* --- messages --- */

int cli_msg_send(CliLink *l, uint32_t room_id, const char *content,
                 uint64_t *ts_ms) {
    long cn = field_len(content, 1, CLI_CONTENT_MAX);
    if (l == NULL || ts_ms == NULL || room_id == 0 || cn < 0) {
        return CLI_ERR_INVALID_ARG;
    }
    uint8_t req[4 + 2 + CLI_CONTENT_MAX];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_u32(&w, room_id);
    pl_put_str(&w, content, (size_t)cn);

    uint8_t *resp;
    uint32_t rlen;
    int rc = request(l, OP_MSG_SEND, &w, OP_MSG_ACK, &resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }
    PlReader r;
    pl_reader_init(&r, resp, rlen);
    rc = read_status(&r);
    uint64_t ts;
    if (rc == 0) {
        if (pl_get_u64(&r, &ts) == PL_OK) {
            *ts_ms = ts;
        } else {
            rc = CLI_ERR_PROTO;
        }
    }
    free(resp);
    return rc;
}

int cli_history(CliLink *l, uint32_t room_id, uint32_t limit,
                CliMessage *out, size_t cap, size_t *count) {
    if (l == NULL || count == NULL || room_id == 0 ||
        limit > CLI_HISTORY_MAX || (out == NULL && cap > 0)) {
        return CLI_ERR_INVALID_ARG;
    }
    uint8_t req[8];
    PlWriter w;
    pl_writer_init(&w, req, sizeof req);
    pl_put_u32(&w, room_id);
    pl_put_u32(&w, limit);

    uint8_t *resp;
    uint32_t rlen;
    int rc = request(l, OP_HISTORY_REQ, &w, OP_HISTORY_RESP, &resp, &rlen);
    if (rc != CLI_OK) {
        return rc;
    }
    PlReader r;
    pl_reader_init(&r, resp, rlen);
    rc = read_status(&r);
    uint32_t resp_room, total;
    if (rc == 0 && (pl_get_u32(&r, &resp_room) != PL_OK ||
                    pl_get_u32(&r, &total) != PL_OK ||
                    resp_room != room_id)) {
        rc = CLI_ERR_PROTO;
    }
    size_t n = 0;
    for (; rc == 0 && n < total && n < cap; ++n) {
        out[n].room_id = room_id;
        rc = read_message(&r, &out[n]);
    }
    if (rc == 0) {
        *count = n;
    }
    free(resp);
    return rc;
}

/* --- parsing --- */

int cli_parse_push(const uint8_t *p, uint32_t len, CliMessage *out) {
    if (p == NULL || out == NULL) {
        return CLI_ERR_INVALID_ARG;
    }
    PlReader r;
    pl_reader_init(&r, p, len);
    if (pl_get_u32(&r, &out->room_id) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    return read_message(&r, out);
}

int cli_parse_error(const uint8_t *p, uint32_t len, uint16_t *code,
                    char *msg, size_t msg_cap) {
    if (p == NULL || code == NULL || msg == NULL || msg_cap == 0) {
        return CLI_ERR_INVALID_ARG;
    }
    PlReader r;
    pl_reader_init(&r, p, len);
    uint16_t c;
    if (pl_get_u16(&r, &c) != PL_OK ||
        pl_get_str_copy(&r, msg, msg_cap) != PL_OK) {
        return CLI_ERR_PROTO;
    }
    *code = c;
    return CLI_OK;
}

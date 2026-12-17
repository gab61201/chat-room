#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "dispatch.h"

#include "net.h"
#include "writer.h"

#include <string.h>
#include <sys/socket.h>
#include <time.h>

/* Business error codes (packet.md §4.8 status values). */
#define STATUS_OK                   0U
#define STATUS_INVALID_CREDENTIALS  1U
#define STATUS_ACCOUNT_EXISTS       2U
#define STATUS_ACCOUNT_BLOCKED      3U
#define STATUS_ROOM_NAME_EXISTS     4U
#define STATUS_ROOM_NOT_FOUND       5U
#define STATUS_ROOM_PASSWORD_REQUIRED 6U
#define STATUS_ROOM_PASSWORD_WRONG  7U
#define STATUS_NOT_ROOM_MEMBER      8U
#define STATUS_INVALID_INPUT        9U
#define STATUS_INTERNAL_ERROR       10U

/* Protocol error codes (packet.md §4.8 error_code values). */
#define PERR_PROTO_ERR    1U
#define PERR_UNAUTHORIZED 2U
#define PERR_QUEUE_FULL   3U
#define PERR_INTERNAL     5U

/* Max rooms in one OP_ROOM_LIST_RESP (docs/dispatch.md 3.8). */
#define DISP_ROOM_LIST_MAX 200U

/* Max OP_MSG_SEND content bytes (packet.md §4.5). */
#define DISP_MSG_CONTENT_MAX 4096U

/* --- small helpers --- */

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

/* Decode one length-prefixed string field (packet.md §4.1).
 * *cur advances past the field. Returns field length, or
 * -1 when the bytes are not there / the field would overrun. */
static int decode_str(const uint8_t *payload, uint32_t payload_len,
                      uint32_t *cur, const uint8_t **out, uint32_t *out_len) {
    if (*cur + 2 > payload_len) {
        return -1;
    }
    uint32_t len = ((uint32_t)payload[*cur] << 8) | payload[*cur + 1];
    *cur += 2;
    if (*cur + len > payload_len) {
        return -1;
    }
    *out = payload + *cur;
    *out_len = len;
    *cur += len;
    return (int)len;
}

/* Send a response; returns DispResult (DISP_OK or DISP_ERR on write
 * failure). */
static int send_response(DispatchCtx *ctx, uint16_t opcode, uint16_t seq,
                         const void *payload, uint32_t len) {
    if (net_send_packet(ctx->client_fd, opcode, seq, payload, len) < 0) {
        return DISP_ERR;
    }
    return DISP_OK;
}

static int send_error(DispatchCtx *ctx, uint16_t seq, uint16_t code,
                      const char *message) {
    uint8_t payload[2 + 256];
    size_t mlen = strlen(message);
    if (mlen > 256) {
        mlen = 256;
    }
    payload[0] = (uint8_t)(code >> 8);
    payload[1] = (uint8_t)(code & 0xFF);
    payload[2] = (uint8_t)(mlen >> 8);
    payload[3] = (uint8_t)(mlen & 0xFF);
    memcpy(payload + 4, message, mlen);
    return send_response(ctx, OP_ERROR_RESP, seq, payload,
                         (uint32_t)(4 + mlen));
}

/* --- register --- */

static int handle_register(DispatchCtx *ctx, const PacketHeader *hdr,
                           const uint8_t *payload, uint32_t payload_len) {
    uint32_t cur = 0;
    const uint8_t *account;
    const uint8_t *password;
    const uint8_t *username;
    uint32_t account_len, password_len, username_len;

    if (decode_str(payload, payload_len, &cur, &account, &account_len) < 0 ||
        decode_str(payload, payload_len, &cur, &password, &password_len) < 0 ||
        decode_str(payload, payload_len, &cur, &username, &username_len) < 0) {
        /* framing error: tell the client, then hang up (packet.md §4.7) */
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed register payload");
        return DISP_CLOSE;
    }

    /* NUL-terminate copies for the db layer (limits: packet.md §4.3) */
    char acc[DB_ACCOUNT_MAX + 1];
    char pwd[DB_PASSWORD_MAX + 1];
    char usr[DB_USERNAME_MAX + 1];
    if (account_len == 0 || account_len > DB_ACCOUNT_MAX ||
        password_len == 0 || password_len > DB_PASSWORD_MAX ||
        username_len == 0 || username_len > DB_USERNAME_MAX) {
        /* business failure: status field, connection stays */
        uint8_t st[2] = {(uint8_t)(STATUS_INVALID_INPUT >> 8),
                         (uint8_t)(STATUS_INVALID_INPUT & 0xFF)};
        return send_response(ctx, OP_REGISTER_RESP, hdr->seq, st, 2);
    }
    memcpy(acc, account, account_len);
    acc[account_len] = '\0';
    memcpy(pwd, password, password_len);
    pwd[password_len] = '\0';
    memcpy(usr, username, username_len);
    usr[username_len] = '\0';

    uint32_t user_id = 0;
    int rc = db_register_user(ctx->db, acc, pwd, usr, &user_id);
    uint16_t status;
    if (rc == DB_OK) {
        status = STATUS_OK;
    } else if (rc == DB_ERR_EXISTS) {
        status = STATUS_ACCOUNT_EXISTS;
    } else {
        status = STATUS_INTERNAL_ERROR;
    }

    uint8_t resp[8];
    resp[0] = (uint8_t)(status >> 8);
    resp[1] = (uint8_t)(status & 0xFF);
    if (status == STATUS_OK) {
        resp[2] = (uint8_t)(user_id >> 24);
        resp[3] = (uint8_t)(user_id >> 16);
        resp[4] = (uint8_t)(user_id >> 8);
        resp[5] = (uint8_t)(user_id & 0xFF);
        return send_response(ctx, OP_REGISTER_RESP, hdr->seq, resp, 6);
    }
    return send_response(ctx, OP_REGISTER_RESP, hdr->seq, resp, 2);
}

/* --- login --- */

static int send_login_status(DispatchCtx *ctx, uint16_t seq, uint16_t status) {
    uint8_t st[2] = {(uint8_t)(status >> 8), (uint8_t)(status & 0xFF)};
    return send_response(ctx, OP_LOGIN_RESP, seq, st, 2);
}

static int handle_login(DispatchCtx *ctx, uint32_t session_index,
                        const PacketHeader *hdr,
                        const uint8_t *payload, uint32_t payload_len) {
    uint32_t cur = 0;
    const uint8_t *account;
    const uint8_t *password;
    uint32_t account_len, password_len;

    if (decode_str(payload, payload_len, &cur, &account, &account_len) < 0 ||
        decode_str(payload, payload_len, &cur, &password, &password_len) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed login payload");
        return DISP_CLOSE;
    }

    char acc[DB_ACCOUNT_MAX + 1];
    char pwd[DB_PASSWORD_MAX + 1];
    if (account_len == 0 || account_len > DB_ACCOUNT_MAX ||
        password_len == 0 || password_len > DB_PASSWORD_MAX) {
        return send_login_status(ctx, hdr->seq, STATUS_INVALID_INPUT);
    }
    memcpy(acc, account, account_len);
    acc[account_len] = '\0';
    memcpy(pwd, password, password_len);
    pwd[password_len] = '\0';

    /* Step 1: resolve the account (docs/dispatch.md §3.4 option A).
     * Unknown account == wrong password to the outside world, and no
     * failure is recorded: the block table cannot key on an unknown id. */
    uint32_t user_id = 0;
    int rc = db_lookup_user_id(ctx->db, acc, &user_id);
    if (rc == DB_ERR_NOT_FOUND) {
        return send_login_status(ctx, hdr->seq, STATUS_INVALID_CREDENTIALS);
    }
    if (rc != DB_OK) {
        return send_login_status(ctx, hdr->seq, STATUS_INTERNAL_ERROR);
    }

    /* Step 2: block check before password verification. */
    int blocked = shm_is_blocked(ctx->shm, user_id);
    if (blocked < 0) {
        return send_login_status(ctx, hdr->seq, STATUS_INTERNAL_ERROR);
    }
    if (blocked == 1) {
        return send_login_status(ctx, hdr->seq, STATUS_ACCOUNT_BLOCKED);
    }

    /* Step 3: verify the password. */
    rc = db_verify_user(ctx->db, acc, pwd, &user_id);
    if (rc == DB_OK) {
        shm_clear_login_fail(ctx->shm, user_id);
        session_t *s = session_get(ctx->sessions, session_index);
        session_set_user(s, user_id);
        /* Online counter edge 1/2: the decrement lives in the Worker's
         * connection teardown (docs/heartbeat.md §4). */
        if (shm_online_add(ctx->shm) != SHM_OK) {
            return send_login_status(ctx, hdr->seq, STATUS_INTERNAL_ERROR);
        }

        char username[DB_USERNAME_MAX + 1];
        if (db_get_username(ctx->db, user_id, username,
                            sizeof(username)) != DB_OK) {
            return send_login_status(ctx, hdr->seq, STATUS_INTERNAL_ERROR);
        }
        size_t ulen = strlen(username);

        uint8_t resp[4 + 2 + 64 + 1];
        uint32_t n = 0;
        resp[n++] = (uint8_t)(STATUS_OK >> 8);
        resp[n++] = (uint8_t)(STATUS_OK & 0xFF);
        resp[n++] = (uint8_t)(user_id >> 24);
        resp[n++] = (uint8_t)(user_id >> 16);
        resp[n++] = (uint8_t)(user_id >> 8);
        resp[n++] = (uint8_t)(user_id & 0xFF);
        resp[n++] = (uint8_t)(ulen >> 8);
        resp[n++] = (uint8_t)(ulen & 0xFF);
        memcpy(resp + n, username, ulen);
        n += (uint32_t)ulen;
        return send_response(ctx, OP_LOGIN_RESP, hdr->seq, resp, n);
    }

    if (rc == DB_ERR_NOT_FOUND) {
        /* The account exists (step 1) but the password did not match:
         * record the failure for the block table. */
        shm_record_login_fail(ctx->shm, user_id);
        return send_login_status(ctx, hdr->seq, STATUS_INVALID_CREDENTIALS);
    }
    return send_login_status(ctx, hdr->seq, STATUS_INTERNAL_ERROR);
}

/* --- server info --- */

/* docs/dispatch.md 3.6: one consistent snapshot of the global counters,
 * answered even before login. */
static int handle_server_info(DispatchCtx *ctx, const PacketHeader *hdr) {
    pthread_mutex_lock(&ctx->shm->lock);
    uint32_t online = ctx->shm->online_users;
    uint32_t rooms = ctx->shm->total_rooms;
    uint64_t requests = ctx->shm->total_requests;
    pthread_mutex_unlock(&ctx->shm->lock);

    uint8_t resp[16];
    for (int i = 0; i < 4; i++) {
        resp[i] = (uint8_t)(online >> (24 - 8 * i));
        resp[4 + i] = (uint8_t)(rooms >> (24 - 8 * i));
    }
    for (int i = 0; i < 8; i++) {
        resp[8 + i] = (uint8_t)(requests >> (56 - 8 * i));
    }
    return send_response(ctx, OP_SERVER_INFO_RESP, hdr->seq, resp,
                         sizeof(resp));
}

/* --- rooms: list / create --- */

static int send_status(DispatchCtx *ctx, uint16_t opcode, uint16_t seq,
                       uint16_t status) {
    uint8_t st[2] = {(uint8_t)(status >> 8), (uint8_t)(status & 0xFF)};
    return send_response(ctx, opcode, seq, st, 2);
}

/* docs/dispatch.md 3.8 */
static int handle_room_list(DispatchCtx *ctx, const PacketHeader *hdr,
                            const uint8_t *payload, uint32_t payload_len) {
    uint32_t cur = 0;
    const uint8_t *kw;
    uint32_t kw_len;
    if (decode_str(payload, payload_len, &cur, &kw, &kw_len) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed room list payload");
        return DISP_CLOSE;
    }
    if (kw_len > DB_ROOM_NAME_MAX) {
        return send_status(ctx, OP_ROOM_LIST_RESP, hdr->seq,
                           STATUS_INVALID_INPUT);
    }
    char keyword[DB_ROOM_NAME_MAX + 1];
    memcpy(keyword, kw, kw_len);
    keyword[kw_len] = '\0';

    DbRoom rooms[DISP_ROOM_LIST_MAX];
    size_t count = 0;
    if (db_list_rooms(ctx->db, keyword, rooms, DISP_ROOM_LIST_MAX,
                      &count) != DB_OK) {
        return send_status(ctx, OP_ROOM_LIST_RESP, hdr->seq,
                           STATUS_INTERNAL_ERROR);
    }

    /* status + room_count + count * (id + name + member_count + private) */
    static uint8_t resp[2 + 4 + DISP_ROOM_LIST_MAX * (4 + 2 + DB_ROOM_NAME_MAX +
                                                       4 + 1)];
    uint32_t n = 0;
    resp[n++] = 0;
    resp[n++] = (uint8_t)STATUS_OK;
    for (int i = 0; i < 4; i++) {
        resp[n++] = (uint8_t)((uint32_t)count >> (24 - 8 * i));
    }
    for (size_t r = 0; r < count; r++) {
        uint32_t id = rooms[r].id;
        size_t nlen = strlen(rooms[r].name);
        for (int i = 0; i < 4; i++) {
            resp[n++] = (uint8_t)(id >> (24 - 8 * i));
        }
        resp[n++] = (uint8_t)(nlen >> 8);
        resp[n++] = (uint8_t)(nlen & 0xFF);
        memcpy(resp + n, rooms[r].name, nlen);
        n += (uint32_t)nlen;
        /* member_count: always 0 until the membership unit */
        resp[n++] = 0; resp[n++] = 0; resp[n++] = 0; resp[n++] = 0;
        resp[n++] = rooms[r].is_private;
    }
    return send_response(ctx, OP_ROOM_LIST_RESP, hdr->seq, resp, n);
}

/* docs/dispatch.md 3.9 */
static int handle_room_create(DispatchCtx *ctx, const PacketHeader *hdr,
                              const uint8_t *payload, uint32_t payload_len) {
    uint32_t cur = 0;
    const uint8_t *name;
    const uint8_t *pass;
    uint32_t name_len, pass_len;
    uint8_t is_private;

    if (decode_str(payload, payload_len, &cur, &name, &name_len) < 0 ||
        cur + 1 > payload_len) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed room create payload");
        return DISP_CLOSE;
    }
    is_private = payload[cur++];
    if (decode_str(payload, payload_len, &cur, &pass, &pass_len) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed room create payload");
        return DISP_CLOSE;
    }

    if (name_len == 0 || name_len > DB_ROOM_NAME_MAX || is_private > 1 ||
        pass_len > DB_ROOM_PASSWORD_MAX || (is_private && pass_len == 0)) {
        return send_status(ctx, OP_ROOM_CREATE_RESP, hdr->seq,
                           STATUS_INVALID_INPUT);
    }
    char rname[DB_ROOM_NAME_MAX + 1];
    char rpass[DB_ROOM_PASSWORD_MAX + 1];
    memcpy(rname, name, name_len);
    rname[name_len] = '\0';
    memcpy(rpass, pass, pass_len);
    rpass[pass_len] = '\0';

    uint32_t room_id = 0;
    int rc = db_create_room(ctx->db, rname, is_private, rpass, &room_id);
    if (rc == DB_ERR_EXISTS) {
        return send_status(ctx, OP_ROOM_CREATE_RESP, hdr->seq,
                           STATUS_ROOM_NAME_EXISTS);
    }
    if (rc == DB_ERR_ARG) {
        return send_status(ctx, OP_ROOM_CREATE_RESP, hdr->seq,
                           STATUS_INVALID_INPUT);
    }
    if (rc != DB_OK) {
        return send_status(ctx, OP_ROOM_CREATE_RESP, hdr->seq,
                           STATUS_INTERNAL_ERROR);
    }

    pthread_mutex_lock(&ctx->shm->lock);
    ctx->shm->total_rooms++;
    pthread_mutex_unlock(&ctx->shm->lock);

    uint8_t resp[6] = {0, (uint8_t)STATUS_OK,
                       (uint8_t)(room_id >> 24), (uint8_t)(room_id >> 16),
                       (uint8_t)(room_id >> 8), (uint8_t)(room_id & 0xFF)};
    return send_response(ctx, OP_ROOM_CREATE_RESP, hdr->seq, resp,
                         sizeof(resp));
}

/* --- rooms: join / leave --- */

static int session_in_room(const session_t *s, uint32_t room_id) {
    for (uint32_t i = 0; i < s->room_count; i++) {
        if (s->rooms[i] == room_id) {
            return 1;
        }
    }
    return 0;
}

/* Connections of THIS Worker currently in the room (docs/dispatch.md 3.10:
 * a per-Worker view until cross-Worker routing exists). */
static uint32_t local_member_count(const session_table_t *t, uint32_t room_id) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < t->cap; i++) {
        const session_t *s = &t->slots[i];
        if (s->fd >= 0 && session_in_room(s, room_id)) {
            n++;
        }
    }
    return n;
}

static int decode_u32(const uint8_t *payload, uint32_t payload_len,
                      uint32_t *cur, uint32_t *out) {
    if (*cur + 4 > payload_len) {
        return -1;
    }
    *out = ((uint32_t)payload[*cur] << 24) | ((uint32_t)payload[*cur + 1] << 16) |
           ((uint32_t)payload[*cur + 2] << 8) | payload[*cur + 3];
    *cur += 4;
    return 0;
}

/* docs/dispatch.md 3.10 */
static int handle_room_join(DispatchCtx *ctx, uint32_t session_index,
                            const PacketHeader *hdr, const uint8_t *payload,
                            uint32_t payload_len) {
    uint32_t cur = 0, room_id;
    const uint8_t *pass;
    uint32_t pass_len;
    if (decode_u32(payload, payload_len, &cur, &room_id) < 0 ||
        decode_str(payload, payload_len, &cur, &pass, &pass_len) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed room join payload");
        return DISP_CLOSE;
    }

    DbRoom room;
    int rc = db_get_room(ctx->db, room_id, &room);
    if (rc == DB_ERR_NOT_FOUND) {
        return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                           STATUS_ROOM_NOT_FOUND);
    }
    if (rc != DB_OK) {
        return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                           STATUS_INTERNAL_ERROR);
    }

    if (room.is_private) {
        if (pass_len == 0) {
            return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                               STATUS_ROOM_PASSWORD_REQUIRED);
        }
        char rpass[DB_ROOM_PASSWORD_MAX + 1];
        if (pass_len > DB_ROOM_PASSWORD_MAX) {
            return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                               STATUS_ROOM_PASSWORD_WRONG);
        }
        memcpy(rpass, pass, pass_len);
        rpass[pass_len] = '\0';
        rc = db_verify_room_password(ctx->db, room_id, rpass);
        if (rc == DB_ERR_BAD_PASSWORD) {
            return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                               STATUS_ROOM_PASSWORD_WRONG);
        }
        if (rc != DB_OK) {
            return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                               STATUS_INTERNAL_ERROR);
        }
    }

    session_t *s = session_get(ctx->sessions, session_index);
    if (session_join_room(s, room_id) != SESS_OK) {
        return send_status(ctx, OP_ROOM_JOIN_RESP, hdr->seq,
                           STATUS_INTERNAL_ERROR);
    }

    uint32_t members = local_member_count(ctx->sessions, room_id);
    uint8_t resp[6] = {0, (uint8_t)STATUS_OK,
                       (uint8_t)(members >> 24), (uint8_t)(members >> 16),
                       (uint8_t)(members >> 8), (uint8_t)(members & 0xFF)};
    return send_response(ctx, OP_ROOM_JOIN_RESP, hdr->seq, resp, sizeof(resp));
}

/* docs/dispatch.md 3.11: silent on success and on "not a member". */
static int handle_room_leave(DispatchCtx *ctx, uint32_t session_index,
                             const PacketHeader *hdr, const uint8_t *payload,
                             uint32_t payload_len) {
    uint32_t cur = 0, room_id;
    if (decode_u32(payload, payload_len, &cur, &room_id) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed room leave payload");
        return DISP_CLOSE;
    }
    session_leave_room(session_get(ctx->sessions, session_index), room_id);
    return DISP_OK;
}

/* --- messages --- */

static uint64_t realtime_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

/* docs/dispatch.md 3.12 */
static int handle_msg_send(DispatchCtx *ctx, uint32_t session_index,
                           const PacketHeader *hdr, const uint8_t *payload,
                           uint32_t payload_len) {
    uint32_t cur = 0, room_id;
    const uint8_t *content;
    uint32_t content_len;
    if (decode_u32(payload, payload_len, &cur, &room_id) < 0 ||
        decode_str(payload, payload_len, &cur, &content, &content_len) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed message payload");
        return DISP_CLOSE;
    }
    if (content_len == 0 || content_len > DISP_MSG_CONTENT_MAX) {
        return send_status(ctx, OP_MSG_ACK, hdr->seq, STATUS_INVALID_INPUT);
    }
    session_t *sender = session_get(ctx->sessions, session_index);
    if (!session_in_room(sender, room_id)) {
        return send_status(ctx, OP_MSG_ACK, hdr->seq, STATUS_NOT_ROOM_MEMBER);
    }

    char name[DB_USERNAME_MAX + 1];
    if (db_get_username(ctx->db, sender->user_id, name, sizeof(name)) !=
        DB_OK) {
        return send_status(ctx, OP_MSG_ACK, hdr->seq, STATUS_INTERNAL_ERROR);
    }
    size_t nlen = strlen(name);
    uint64_t ts = realtime_ms();

    /* OP_MSG_PUSH payload: room_id, sender_name, server_ts_ms, content. */
    static uint8_t push[4 + 2 + DB_USERNAME_MAX + 8 + 2 + DISP_MSG_CONTENT_MAX];
    uint32_t n = 0;
    for (int i = 0; i < 4; i++) {
        push[n++] = (uint8_t)(room_id >> (24 - 8 * i));
    }
    push[n++] = (uint8_t)(nlen >> 8);
    push[n++] = (uint8_t)(nlen & 0xFF);
    memcpy(push + n, name, nlen);
    n += (uint32_t)nlen;
    for (int i = 0; i < 8; i++) {
        push[n++] = (uint8_t)(ts >> (56 - 8 * i));
    }
    push[n++] = (uint8_t)(content_len >> 8);
    push[n++] = (uint8_t)(content_len & 0xFF);
    memcpy(push + n, content, content_len);
    n += content_len;

    /* Persistence first (docs/dispatch.md 3.12): once the message is queued
     * the ACK is truthful. A full queue is refused before anybody is told
     * about the message, so a retry cannot produce duplicates. */
    if (ctx->writer_fd >= 0) {
        DbMessage dm = {room_id, sender->user_id, ts,
                        (const char *)content, content_len};
        int wrc = writer_send(ctx->writer_fd, &dm);
        if (wrc == WRITER_ERR_FULL) {
            return send_error(ctx, hdr->seq, PERR_QUEUE_FULL,
                              "write queue full");
        }
        if (wrc != WRITER_OK) {
            return send_status(ctx, OP_MSG_ACK, hdr->seq,
                               STATUS_INTERNAL_ERROR);
        }
    }

    /* Best-effort delivery to every OTHER connection of this Worker in the
     * room; a failing peer is skipped (its own epoll event closes it). */
    for (uint32_t i = 0; i < ctx->sessions->cap; i++) {
        const session_t *peer = &ctx->sessions->slots[i];
        if (i == session_index || peer->fd < 0 || !session_in_room(peer, room_id)) {
            continue;
        }
        net_send_packet(peer->fd, OP_MSG_PUSH, 0, push, n);
    }

    /* Hand the same payload to the Master for the other Workers
     * (docs/broadcast.md). Best-effort and non-blocking: a full channel or
     * a vanished Master only costs remote listeners this one message. */
    if (ctx->bcast_fd >= 0) {
        (void)send(ctx->bcast_fd, push, n, MSG_DONTWAIT);
    }

    uint8_t ack[10] = {0, (uint8_t)STATUS_OK};
    for (int i = 0; i < 8; i++) {
        ack[2 + i] = (uint8_t)(ts >> (56 - 8 * i));
    }
    return send_response(ctx, OP_MSG_ACK, hdr->seq, ack, sizeof(ack));
}

/* --- OP_HISTORY_REQ (docs/dispatch.md 3.13) --- */

#define DISP_HISTORY_DEFAULT 50U

static int handle_history(DispatchCtx *ctx, uint32_t session_index,
                          const PacketHeader *hdr, const uint8_t *payload,
                          uint32_t payload_len) {
    uint32_t cur = 0, room_id, limit;
    if (decode_u32(payload, payload_len, &cur, &room_id) < 0 ||
        decode_u32(payload, payload_len, &cur, &limit) < 0) {
        send_error(ctx, hdr->seq, PERR_PROTO_ERR, "malformed history request");
        return DISP_CLOSE;
    }
    if (limit == 0) {
        limit = DISP_HISTORY_DEFAULT;
    } else if (limit > DB_HISTORY_MAX) {
        limit = DB_HISTORY_MAX;
    }
    session_t *s = session_get(ctx->sessions, session_index);
    if (!session_in_room(s, room_id)) {
        return send_status(ctx, OP_HISTORY_RESP, hdr->seq,
                           STATUS_NOT_ROOM_MEMBER);
    }

    static DbHistoryMsg hist[DB_HISTORY_MAX];
    size_t count = 0;
    if (db_load_history(ctx->db, room_id, limit, hist, &count) != DB_OK) {
        return send_status(ctx, OP_HISTORY_RESP, hdr->seq,
                           STATUS_INTERNAL_ERROR);
    }

    /* The whole response must fit one packet: drop from the OLDEST end until
     * it does, so what is left is the newest contiguous run. */
    size_t first = 0, bytes = 10;
    for (size_t i = count; i > 0; i--) {
        size_t sz = 2 + strlen(hist[i - 1].sender_name) + 8 + 2 +
                    hist[i - 1].content_len;
        if (bytes + sz > PROTO_MAX_PAYLOAD) {
            first = i;
            break;
        }
        bytes += sz;
    }

    static uint8_t out[PROTO_MAX_PAYLOAD];
    uint32_t n = 0;
    out[n++] = 0;
    out[n++] = (uint8_t)STATUS_OK;
    for (int i = 0; i < 4; i++) {
        out[n++] = (uint8_t)(room_id >> (24 - 8 * i));
    }
    uint32_t kept = (uint32_t)(count - first);
    for (int i = 0; i < 4; i++) {
        out[n++] = (uint8_t)(kept >> (24 - 8 * i));
    }
    for (size_t i = first; i < count; i++) {
        const DbHistoryMsg *m = &hist[i];
        size_t nlen = strlen(m->sender_name);
        out[n++] = (uint8_t)(nlen >> 8);
        out[n++] = (uint8_t)(nlen & 0xFF);
        memcpy(out + n, m->sender_name, nlen);
        n += (uint32_t)nlen;
        for (int b = 0; b < 8; b++) {
            out[n++] = (uint8_t)(m->server_ts_ms >> (56 - 8 * b));
        }
        out[n++] = (uint8_t)(m->content_len >> 8);
        out[n++] = (uint8_t)(m->content_len & 0xFF);
        memcpy(out + n, m->content, m->content_len);
        n += m->content_len;
    }
    return send_response(ctx, OP_HISTORY_RESP, hdr->seq, out, n);
}

int dispatch_deliver_push(DispatchCtx *ctx, const uint8_t *buf, uint32_t len) {
    if (ctx == NULL || ctx->sessions == NULL || buf == NULL || len < 4) {
        return 0;
    }
    uint32_t room_id = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
                       ((uint32_t)buf[2] << 8) | buf[3];
    int pushed = 0;
    for (uint32_t i = 0; i < ctx->sessions->cap; i++) {
        const session_t *peer = &ctx->sessions->slots[i];
        if (peer->fd < 0 || !session_in_room(peer, room_id)) {
            continue;
        }
        if (net_send_packet(peer->fd, OP_MSG_PUSH, 0, buf, len) == 0) {
            pushed++;
        }
    }
    return pushed;
}

/* --- entry point --- */

int dispatch_packet(DispatchCtx *ctx, uint32_t session_index,
                    const PacketHeader *hdr,
                    const uint8_t *payload, uint32_t payload_len) {
    if (ctx == NULL || ctx->db == NULL || ctx->shm == NULL ||
        ctx->sessions == NULL || hdr == NULL) {
        return DISP_ERR;
    }
    if (payload == NULL && payload_len > 0) {
        return DISP_ERR;
    }

    /* Preamble: liveness proof + request counter (docs/dispatch.md §3.1). */
    session_touch(session_get(ctx->sessions, session_index), now_ms());
    shm_inc_requests(ctx->shm);

    switch (hdr->opcode) {
    case OP_REGISTER_REQ:
        return handle_register(ctx, hdr, payload, payload_len);
    case OP_LOGIN_REQ:
        return handle_login(ctx, session_index, hdr, payload, payload_len);
    case OP_SERVER_INFO_REQ:
        return handle_server_info(ctx, hdr);
    case OP_PONG:
        /* Heartbeat reply: the preamble's session_touch already cleared
         * pending_ping (any packet is a liveness proof). No response —
         * the probe cadence carries the confirmation semantics
         * (docs/heartbeat.md §5). Allowed unauthenticated (packet.md
         * §4.1 whitelist). */
        return DISP_OK;
    default:
        break;
    }

    /* Not implemented in this unit: authorize, then refuse politely. */
    session_t *s = session_get(ctx->sessions, session_index);
    if (s == NULL || s->user_id == 0) {
        return send_error(ctx, hdr->seq, PERR_UNAUTHORIZED,
                          "login required");
    }
    if (hdr->opcode == OP_ROOM_LIST_REQ) {
        return handle_room_list(ctx, hdr, payload, payload_len);
    }
    if (hdr->opcode == OP_ROOM_CREATE_REQ) {
        return handle_room_create(ctx, hdr, payload, payload_len);
    }
    if (hdr->opcode == OP_ROOM_JOIN_REQ) {
        return handle_room_join(ctx, session_index, hdr, payload, payload_len);
    }
    if (hdr->opcode == OP_ROOM_LEAVE) {
        return handle_room_leave(ctx, session_index, hdr, payload, payload_len);
    }
    if (hdr->opcode == OP_MSG_SEND) {
        return handle_msg_send(ctx, session_index, hdr, payload, payload_len);
    }
    if (hdr->opcode == OP_HISTORY_REQ) {
        return handle_history(ctx, session_index, hdr, payload, payload_len);
    }
    if (hdr->opcode == OP_LOGOUT) {
        /* No response (packet.md 4.3). The Worker's connection teardown
         * does the online_users decrement and session removal
         * (docs/dispatch.md 3.7). */
        return DISP_CLOSE;
    }
    return send_error(ctx, hdr->seq, PERR_INTERNAL, "not implemented");
}
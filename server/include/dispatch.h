#ifndef CHAT_DISPATCH_H
#define CHAT_DISPATCH_H

/* Worker business dispatch (docs/dispatch.md).
 *
 * Receives one fully framed packet (net_recv_packet already validated
 * magic/CRC/length) and routes it by OpCode:
 *
 *   - OP_REGISTER_REQ -> db_register_user, OP_REGISTER_RESP
 *   - OP_LOGIN_REQ    -> block check (shm) + db_verify_user,
 *                        OP_LOGIN_RESP, session user_id on success
 *   - anything else   -> OP_ERROR_RESP (UNAUTHORIZED when not logged
 *                        in, INTERNAL_ERROR "not implemented" when
 *                        logged in); the connection stays alive.
 *
 * Every packet updates the session liveness timestamp and bumps the
 * shm total_requests counter. Heartbeats, logout, server_info, rooms,
 * messages and history are later units; online_users is intentionally
 * untouched here (both edges go into the session-lifecycle unit).
 */

#include "protocol.h"

#include "db.h"
#include "shm.h"
#include "session.h"

typedef struct {
    int              client_fd; /* responses are sent here */
    Db              *db;        /* accounts access */
    shm_global_t    *shm;       /* total_requests, login block table */
    session_table_t *sessions;  /* connection session states */
    int              writer_fd; /* send end of the Writer queue
                                 * (docs/writer.md); < 0 = no Writer, the
                                 * persistence step of OP_MSG_SEND is
                                 * skipped. Every constructor must set it. */
    int              bcast_fd;  /* Worker end of the broadcast channel
                                 * (docs/broadcast.md); < 0 = none, nothing
                                 * is broadcast. Every constructor must set
                                 * it. */
} DispatchCtx;

typedef enum {
    DISP_OK    = 0,   /* handled; keep the connection */
    DISP_CLOSE = 1,   /* caller must close the connection: after a
                       * protocol-level error (OP_ERROR_RESP(PROTO_ERR)
                       * already sent) or after OP_LOGOUT (no response) */
    DISP_ERR   = -500 /* response write failed (client gone): caller
                       * closes and reports the close to the Master */
} DispResult;

/* Handle one validated packet. session_index is the connection's slot
 * in ctx->sessions (taken from epoll data by the caller). hdr/payload
 * are the decoded packet (payload may be NULL when payload_len == 0).
 * Returns DispResult. */
int dispatch_packet(DispatchCtx *ctx, uint32_t session_index,
                    const PacketHeader *hdr,
                    const uint8_t *payload, uint32_t payload_len);

/* Deliver one broadcast datagram (an OP_MSG_PUSH payload, docs/broadcast.md)
 * to every connection of this Worker whose session is in the room named by
 * its first 4 bytes. Best-effort: a failing peer is skipped. Payloads
 * shorter than 4 bytes are ignored. Returns the number of connections
 * written to. */
int dispatch_deliver_push(DispatchCtx *ctx, const uint8_t *buf, uint32_t len);

#endif /* CHAT_DISPATCH_H */
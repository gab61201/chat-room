#ifndef CHAT_IPC_H
#define CHAT_IPC_H

/* Internal IPC messages over the Master<->Worker UDS socketpair.
 *
 * These are NOT part of the client wire protocol (docs/packet.md).
 * The UDS is a byte stream: a single writer per direction, so messages
 * never interleave, but readers must accumulate bytes until a full
 * worker_msg_t is available (partial reads are possible).
 *
 * Close-count piggyback: docs/server.md §2.4 event ② — the Worker must
 * tell the Master when connections close so the assigned[N] quota
 * counters stay in sync.
 */

#include <stdint.h>

/* Largest broadcast datagram on the Worker<->Master SEQPACKET channels: one
 * OP_MSG_PUSH payload (docs/broadcast.md). */
#define IPC_BCAST_MAX 4352U

typedef enum {
    /* Worker -> Master: `count` client connections closed by this Worker. */
    WORKER_MSG_CONNECTIONS_CLOSED = 1
} WorkerMsgType;

typedef struct {
    uint32_t type;  /* WorkerMsgType */
    uint32_t count; /* message-specific payload; see each type */
} worker_msg_t;

#endif /* CHAT_IPC_H */
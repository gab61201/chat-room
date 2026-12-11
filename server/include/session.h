#ifndef CHAT_SESSION_H
#define CHAT_SESSION_H

/* Per-connection session table (docs/session.md, docs/server.md §3.2).
 *
 * Each Worker owns one table tracking the state of every client
 * connection it holds: login identity, liveness timestamps and room
 * membership. This state never enters Shared Memory — it is private
 * knowledge of the Worker that holds the fd.
 *
 * The module is pure in-memory: no sockets, no shm, no DB, no clock
 * calls. Callers pass CLOCK_MONOTONIC milliseconds (now_ms) so tests
 * fully control time. Heartbeat scheduling decisions are a later unit;
 * this module only stores and updates the fields.
 *
 * No locking: each table is accessed by a single Worker process only.
 */

#include <stdint.h>

typedef enum {
    SESS_OK            = 0,
    SESS_ERR_ARG       = -300, /* NULL pointer, fd < 0, zero capacity */
    SESS_ERR_FULL      = -301, /* table full (count == cap) or room list full */
    SESS_ERR_NOT_FOUND = -302  /* no session with that fd / room not joined */
} SessionError;

/* One connection's state. Empty slots have fd == -1. */
typedef struct {
    int      fd;            /* client socket; -1 = empty slot */
    uint32_t user_id;       /* 0 until login succeeds */
    uint64_t last_recv_ms;  /* last packet received (CLOCK_MONOTONIC ms) */
    uint64_t next_ping_at;  /* when to send OP_PING (heartbeat unit reads) */
    uint8_t  pending_ping;  /* PINGs sent without a matching PONG */
    uint32_t rooms_cap;     /* room list capacity (set by session_table_init) */
    uint32_t room_count;
    uint32_t *rooms;        /* room ids; capacity = rooms_cap, owned by table */
} session_t;

/* Fixed-capacity table: one allocation, slots never move. cap is chosen
 * from the per-Worker connection cap (server.md §2.5), so a growable
 * store would only invalidate the indices stored in epoll data. */
typedef struct {
    uint32_t     cap;       /* slot capacity, fixed after init */
    uint32_t     max_rooms; /* room list capacity per session */
    uint32_t     count;     /* sessions in use */
    session_t   *slots;     /* cap entries, owned by the table */
} session_table_t;

/* --- lifecycle --- */

/* Initialize: allocate cap slots (all fd = -1). Returns SESS_OK or
 * negative SessionError (SESS_ERR_ARG on NULL table or zero cap /
 * max_rooms; nothing is allocated on failure). */
int session_table_init(session_table_t *t, uint32_t cap, uint32_t max_rooms);

/* Free slots. Safe on a table that was never initialized (no-op). */
void session_table_destroy(session_table_t *t);

/* --- add / find --- */

/* Create a session for fd: user_id = 0, last_recv_ms = next_ping_at =
 * now_ms, pending_ping = 0, no rooms. Returns the slot index
 * (usable as epoll_event.data) or a negative SessionError. */
int session_add(session_table_t *t, int fd, uint64_t now_ms);

/* Linear search by fd (O(n), n <= per-Worker cap; revisit only if
 * chat-bench shows a hotspot). Returns the slot index or
 * SESS_ERR_NOT_FOUND / SESS_ERR_ARG. */
int session_find_fd(const session_table_t *t, int fd);

/* Slot pointer by index; NULL if table or index out of range. For
 * epoll callbacks that carry the index in epoll_event.data. */
session_t *session_get(const session_table_t *t, uint32_t index);

/* --- remove --- */

/* Remove the session for fd: slot reset to empty, count -= 1. Returns
 * SESS_OK, SESS_ERR_NOT_FOUND or SESS_ERR_ARG. Only touches this
 * table: shm online_users and cross-process room membership are the
 * caller's responsibility (Worker session cleanup, server.md §3.3). */
int session_remove_fd(session_table_t *t, int fd);

/* --- state updates (called by later units) --- */

/* Any packet received: last_recv_ms = now_ms, pending_ping = 0
 * (server.md §3.3 rule 2: any packet proves liveness). */
void session_touch(session_t *s, uint64_t now_ms);

/* Login succeeded: record user_id. */
void session_set_user(session_t *s, uint32_t user_id);

/* Room membership. join: SESS_OK; already a member is idempotent
 * (no duplicate); full list returns SESS_ERR_FULL.
 * leave: removes and returns SESS_OK; not a member returns
 * SESS_ERR_NOT_FOUND. NULL session returns SESS_ERR_ARG. */
int session_join_room(session_t *s, uint32_t room_id);
int session_leave_room(session_t *s, uint32_t room_id);

#endif /* CHAT_SESSION_H */
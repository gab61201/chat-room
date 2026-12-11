#ifndef CHAT_WORKER_H
#define CHAT_WORKER_H

/* Worker process (docs/server.md §1, §3.1; docs/worker_integration.md).
 *
 * Owns one end of a socketpair with the Master and an epoll set. The UDS
 * carries Master->Worker SCM_RIGHTS client-fd dispatches; received client
 * fds join the same epoll set. Client packets go through net_recv_packet
 * and dispatch_packet (register/login business, docs/dispatch.md); the
 * Worker also owns the per-connection session table (docs/session.md).
 *
 * Connection teardown: EOF, hard errors and protocol-level errors close
 * the fd and report the close count to the Master over the UDS
 * (docs/server.md §2.4 event ②). EOF on the UDS itself (Master shutdown
 * or death) ends the loop.
 */

#include "dispatch.h"
#include "session.h"

/* Per-Worker session table sizing (docs/worker_integration.md §2.1):
 * the slot cap mirrors the per-Worker connection cap safe value from
 * server.md §2.5; the room-list cap is a default pending product
 * decisions. */
#define WORKER_SESS_CAP        4096U
#define WORKER_SESS_MAX_ROOMS    64U

/* Heartbeat defaults (docs/server.md §3.3, docs/heartbeat.md §2):
 * probe every connection every 30 s; two consecutive misses kill it. */
#define WORKER_PING_INTERVAL_MS 30000U
#define WORKER_PONG_MISS_LIMIT     2U

typedef struct {
    int uds_fd; /* socketpair end owned by this Worker */
    int epfd;   /* epoll fd watching uds_fd */
    session_table_t sessions; /* private per-connection states */
    DispatchCtx biz;  /* copied at start: db/shm borrowed from the caller;
                       * biz.client_fd is overwritten per event */
    uint64_t ping_interval_ms; /* probe cadence; defaults set by
                                * worker_start, tests may shorten */
    uint8_t  pong_miss_limit;  /* consecutive misses before recycling */
} Worker;

/* Takes ownership of uds_fd, builds the epoll set watching EPOLLIN, and
 * initializes the session table (WORKER_SESS_CAP / WORKER_SESS_MAX_ROOMS).
 *
 * biz must be non-NULL with db/shm/sessions set, and biz->sessions must
 * point at out->sessions (the Worker validates this and fails otherwise,
 * so session updates never silently land in the wrong table). The Worker
 * copies biz by value and borrows db/shm: it never closes db or detaches
 * shm.
 *
 * Returns 0 on success; on failure releases allocated resources and
 * returns a negative errno-style code. */
int worker_start(int uds_fd, DispatchCtx *biz, Worker *out);

/* Runs the epoll loop until the peer end hits EOF.
 * Returns 0 on graceful exit (EOF), negative on fatal error. */
int worker_run(Worker *w);

/* Closes uds_fd, epfd and destroys the session table. Idempotent. */
void worker_stop(Worker *w);

#endif /* CHAT_WORKER_H */
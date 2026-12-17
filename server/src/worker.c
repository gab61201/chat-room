#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include "ipc.h"
#include "log.h"
#include "net.h"

#include <errno.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* CLOCK_MONOTONIC milliseconds — same time base as the session table
 * and shm (docs/heartbeat.md §2). */
static uint64_t worker_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

int worker_start(int uds_fd, DispatchCtx *biz, Worker *out) {
    out->uds_fd = -1;
    out->epfd = -1;

    if (biz == NULL || biz->db == NULL || biz->shm == NULL ||
        biz->sessions == NULL) {
        return -EINVAL;
    }
    /* The session table lives inside the Worker; biz->sessions must
     * reference the same table or updates would silently vanish. */
    if (biz->sessions != &out->sessions) {
        return -EINVAL;
    }

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) return -errno;

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = uds_fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, uds_fd, &ev) < 0) {
        int err = errno;
        /* Ownership of uds_fd transferred on entry: release it on failure. */
        close(epfd);
        close(uds_fd);
        return -err;
    }

    if (session_table_init(&out->sessions, WORKER_SESS_CAP,
                           WORKER_SESS_MAX_ROOMS) != SESS_OK) {
        int err = errno;
        close(epfd);
        close(uds_fd);
        return err != 0 ? -err : -ENOMEM;
    }

    /* Broadcast channel (docs/broadcast.md): ownership of biz->bcast_fd also
     * transfers to the Worker. */
    if (biz->bcast_fd >= 0) {
        ev.data.fd = biz->bcast_fd;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, biz->bcast_fd, &ev) < 0) {
            int err = errno;
            close(epfd);
            close(uds_fd);
            close(biz->bcast_fd);
            session_table_destroy(&out->sessions);
            return -err;
        }
    }

    out->uds_fd = uds_fd;
    out->epfd = epfd;
    out->biz = *biz; /* copy by value: the caller's ctx may be a local */
    out->ping_interval_ms = WORKER_PING_INTERVAL_MS;
    out->pong_miss_limit = WORKER_PONG_MISS_LIMIT;
    return 0;
}

/* Handle one readable event on the Master UDS: receive dispatched client
 * fds via SCM_RIGHTS and add them to the epoll set.
 *
 * Returns 0 = keep running (fd added, or a payload-only message which is
 * discarded — broadcast routing is a later unit), 1 = Master channel EOF
 * (shutdown or death: exit gracefully), negative = fatal error. */
static int worker_handle_uds(Worker *w) {
    struct msghdr msg;
    struct iovec iov;
    char payload[64];
    char ctrl[CMSG_SPACE(sizeof(int))];

    memset(&msg, 0, sizeof(msg));
    iov.iov_base = payload;
    iov.iov_len = sizeof(payload);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof(ctrl);

    ssize_t r = recvmsg(w->uds_fd, &msg, 0);
    if (r == 0) return 1; /* EOF: Master closed its end or died */
    if (r < 0) {
        if (errno == EAGAIN || errno == EINTR) return 0; /* spurious wakeup */
        return -errno;
    }

    int fd = -1;
    struct cmsghdr *cm;
    for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
            cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
            memcpy(&fd, CMSG_DATA(cm), sizeof(int));
            /* One fd per dispatch message in this design; take the first. */
            break;
        }
    }
    if (fd < 0) return 0; /* no fd attached: nothing to own, stay alive */

    /* Register the connection in the session table first. A fd that never
     * made it into the table is not this Worker's quota: if the table is
     * full, close it silently — reporting the close would double-deduct
     * the Master's assigned counters (docs/worker_integration.md §3). */
    if (session_add(&w->sessions, fd, worker_now_ms()) < 0) {
        close(fd);
        return 0;
    }

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        int err = errno;
        session_remove_fd(&w->sessions, fd);
        close(fd);
        return -err;
    }
    return 0;
}

/* A broadcast datagram from the Master: push it to our local room members
 * (docs/broadcast.md). Bounded batch per wakeup. On EOF the Master is gone:
 * stop watching the channel; the control UDS drives the actual shutdown. */
static void worker_handle_bcast(Worker *w) {
    static uint8_t buf[IPC_BCAST_MAX];
    for (int k = 0; k < 16; k++) {
        ssize_t r = recv(w->biz.bcast_fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (r < 0) return; /* EAGAIN (drained) or transient error */
        if (r == 0) {
            epoll_ctl(w->epfd, EPOLL_CTL_DEL, w->biz.bcast_fd, NULL);
            close(w->biz.bcast_fd);
            w->biz.bcast_fd = -1;
            return;
        }
        dispatch_deliver_push(&w->biz, buf, (uint32_t)r);
    }
}

/* Report `count` closed connections to the Master (docs/server.md §2.4
 * event ②). The UDS is a stream: loop until the whole struct is written. */
static int worker_notify_closed(Worker *w, uint32_t count) {
    worker_msg_t msg;
    msg.type = WORKER_MSG_CONNECTIONS_CLOSED;
    msg.count = count;

    const unsigned char *p = (const unsigned char *)&msg;
    size_t left = sizeof(msg);
    while (left > 0) {
        ssize_t n = write(w->uds_fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

/* Drain unread input before close(): closing a socket with pending
 * received data makes the kernel send RST instead of FIN, which can
 * destroy responses the peer has not read yet (e.g. our ERROR_RESP).
 * Bounded loop: a flooding peer cannot spin us forever. */
static void worker_drain_fd(int fd) {
    char buf[512];
    for (int i = 0; i < 8; i++) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) {
            break; /* EOF, EAGAIN, or error: nothing more to drain */
        }
    }
}

/* Close a client connection and report it. A logged-in session also
 * decrements the shm online counter BEFORE the notice goes out, so the
 * Master (or a test) observing the notice sees the balanced count
 * (docs/heartbeat.md §4). Returns 0, or negative when the Master channel
 * is broken (fatal: the Master resets the quota via event ③). */
static int worker_close_client(Worker *w, int fd) {
    /* session_get takes an index, not an fd: resolve first. */
    int idx = session_find_fd(&w->sessions, fd);
    session_t *s = idx >= 0 ? session_get(&w->sessions, (uint32_t)idx) : NULL;
    if (s != NULL && s->user_id != 0) {
        /* Underflow would mean a counter bug: log and ignore, never
         * crash a live Worker over bookkeeping. */
        if (shm_online_sub(w->biz.shm) != SHM_OK) {
            log_msg(LOG_WARN, "worker: online_users underflow on fd %d close",
                    fd);
        }
    }
    worker_drain_fd(fd);
    close(fd);
    session_remove_fd(&w->sessions, fd);
    return worker_notify_closed(w, 1);
}

/* Handle one readable event on a client fd (docs/worker_integration.md
 * §3). Returns 0 = keep running, negative = fatal error. */
static int worker_handle_client(Worker *w, int fd) {
    /* 64 KB payload buffer: static to keep the epoll stack small. */
    static uint8_t payload[PROTO_MAX_PAYLOAD];
    PacketHeader hdr;

    int n = net_recv_packet(fd, &hdr, payload, sizeof(payload));
    if (n >= 0) {
        int idx = session_find_fd(&w->sessions, fd);
        if (idx < 0) {
            /* Defensive: fd not in the table (should not happen). Close
             * without dispatch and without a Master report — the fd was
             * never counted against this Worker's quota. */
            close(fd);
            return 0;
        }
        DispatchCtx ctx = w->biz;
        ctx.client_fd = fd;
        int rc = dispatch_packet(&ctx, (uint32_t)idx, &hdr, payload,
                                 (uint32_t)n);
        if (rc == DISP_OK) {
            return 0;
        }
        return worker_close_client(w, fd);
    }

    if (n == PROTO_ERR_BAD_MAGIC || n == PROTO_ERR_BAD_CRC) {
        /* packet.md §4.7: report then hang up. The header is not
         * trustworthy, so seq is fixed at 0. */
        static const uint8_t err_payload[] = {
            0x00, 0x01,             /* error_code = PROTO_ERR */
            0x00, 0x0C,             /* message length = 12 */
            'p','r','o','t','o',' ','e','r','r','o','r','!'
        };
        net_send_packet(fd, OP_ERROR_RESP, 0, err_payload,
                        sizeof(err_payload)); /* best effort */
        return worker_close_client(w, fd);
    }

    /* NET_ERR_EOF / NET_ERR_IO / NET_ERR_TIMEOUT / PROTO_ERR_TOO_LARGE /
     * PROTO_ERR_BUF_TOO_SMALL / PROTO_ERR_TRUNCATED: hang up silently. */
    return worker_close_client(w, fd);
}

/* Heartbeat sweep (docs/heartbeat.md §3): for every session whose
 * deadline has passed, either recycle it (too many missed PONGs) or
 * probe it with OP_PING. Returns 0, or negative when the Master channel
 * is broken. */
static int worker_heartbeat_scan(Worker *w, uint64_t now) {
    for (uint32_t i = 0; i < w->sessions.cap; i++) {
        session_t *s = session_get(&w->sessions, i);
        if (s->fd < 0 || now < s->next_ping_at) {
            continue; /* empty slot or not due yet */
        }

        if (s->pending_ping > w->pong_miss_limit) {
            /* server.md §3.3 rule 3: too many misses — recycle. */
            int rc = worker_close_client(w, s->fd);
            if (rc < 0) return rc;
            continue;
        }

        if (net_send_packet(s->fd, OP_PING, 0, NULL, 0) < 0) {
            /* Client is gone: same outcome as a miss. */
            int rc = worker_close_client(w, s->fd);
            if (rc < 0) return rc;
            continue;
        }
        s->pending_ping += 1;
        s->next_ping_at = now + w->ping_interval_ms;
    }
    return 0;
}

/* Milliseconds until the next probe is due (0 = now), or -1 when no
 * session exists and the loop may block indefinitely. */
static int worker_next_deadline_ms(const Worker *w, uint64_t now) {
    int timeout = -1;
    for (uint32_t i = 0; i < w->sessions.cap; i++) {
        session_t *s = session_get(&w->sessions, i);
        if (s->fd < 0) continue;
        int diff = (int)(s->next_ping_at > now ? s->next_ping_at - now : 0);
        if (timeout < 0 || diff < timeout) {
            timeout = diff;
        }
    }
    return timeout;
}

int worker_run(Worker *w) {
    struct epoll_event evs[16];
    for (;;) {
        uint64_t now = worker_now_ms();
        int n = epoll_wait(w->epfd, evs, 16, worker_next_deadline_ms(w, now));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        for (int i = 0; i < n; i++) {
            int fd = evs[i].data.fd;

            if (w->biz.bcast_fd >= 0 && fd == w->biz.bcast_fd) {
                worker_handle_bcast(w);
                continue;
            }

            if (fd == w->uds_fd) {
                int rc = worker_handle_uds(w);
                if (rc == 1) return 0;  /* Master channel EOF */
                if (rc < 0) return rc;  /* fatal */
                continue;
            }

            int rc = worker_handle_client(w, fd);
            if (rc < 0) return rc; /* Master channel broken: die */
        }

        /* Probe due connections (also fires on a bare timeout). */
        int rc = worker_heartbeat_scan(w, worker_now_ms());
        if (rc < 0) return rc;
    }
}

void worker_stop(Worker *w) {
    if (w->epfd >= 0) {
        close(w->epfd);
        w->epfd = -1;
    }
    if (w->uds_fd >= 0) {
        close(w->uds_fd);
        w->uds_fd = -1;
    }
    if (w->biz.bcast_fd >= 0) {
        close(w->biz.bcast_fd);
        w->biz.bcast_fd = -1;
    }
    session_table_destroy(&w->sessions);
}
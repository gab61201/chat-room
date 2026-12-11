#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include "ipc.h"
#include "net.h"

#include <errno.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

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

    out->uds_fd = uds_fd;
    out->epfd = epfd;
    out->biz = *biz; /* copy by value: the caller's ctx may be a local */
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
    if (session_add(&w->sessions, fd, 0) < 0) {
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

/* Close a client connection and report it. Returns 0, or negative when
 * the Master channel is broken (fatal: the Master resets the quota via
 * event ③). */
static int worker_close_client(Worker *w, int fd) {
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

int worker_run(Worker *w) {
    struct epoll_event evs[16];
    for (;;) {
        int n = epoll_wait(w->epfd, evs, 16, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        for (int i = 0; i < n; i++) {
            int fd = evs[i].data.fd;

            if (fd == w->uds_fd) {
                int rc = worker_handle_uds(w);
                if (rc == 1) return 0;  /* Master channel EOF */
                if (rc < 0) return rc;  /* fatal */
                continue;
            }

            int rc = worker_handle_client(w, fd);
            if (rc < 0) return rc; /* Master channel broken: die */
        }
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
    session_table_destroy(&w->sessions);
}
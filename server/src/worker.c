#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include "ipc.h"

#include <errno.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

int worker_start(int uds_fd, Worker *out) {
    out->uds_fd = -1;
    out->epfd = -1;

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
    out->uds_fd = uds_fd;
    out->epfd = epfd;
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

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        int err = errno;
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

            /* Client fd: read and discard (packet parsing is a later
             * unit). EOF — or a hard error — means the connection is
             * gone: close it and report the close to the Master. */
            char buf[256];
            ssize_t r = read(fd, buf, sizeof(buf));
            if (r > 0 || (r < 0 && (errno == EAGAIN || errno == EINTR))) {
                continue;
            }
            close(fd);
            int nrc = worker_notify_closed(w, 1);
            if (nrc < 0) {
                /* Master channel broken: die. The Master will see EOF on
                 * this Worker's UDS and reset its quota (event ③). */
                return nrc;
            }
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
}
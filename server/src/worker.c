#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include <errno.h>
#include <sys/epoll.h>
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

int worker_run(Worker *w) {
    struct epoll_event evs[16];
    for (;;) {
        int n = epoll_wait(w->epfd, evs, 16, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        for (int i = 0; i < n; i++) {
            /* Skeleton: drain the UDS. read() == 0 means the peer closed
             * (Master shutdown or peer death) -> graceful exit. Bytes are
             * discarded; packet parsing is a later unit. */
            char buf[256];
            ssize_t r = read(w->uds_fd, buf, sizeof(buf));
            if (r == 0) return 0; /* EOF */
            if (r < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                return -errno;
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
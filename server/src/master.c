#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "master.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

int master_start(const char *host, uint16_t port, Master *out) {
    out->listen_fd = -1;
    out->signal_fd = -1;
    out->epfd = -1;
    out->shm = NULL;

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return -errno;

    int one = 1;
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0) {
        int err = errno;
        close(listen_fd);
        return -err;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        close(listen_fd);
        return -EINVAL;
    }

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = errno;
        close(listen_fd);
        return -err;
    }

    if (listen(listen_fd, 128) < 0) {
        int err = errno;
        close(listen_fd);
        return -err;
    }
    out->listen_fd = listen_fd;

    /* Shared-memory region for global state (docs/server.md §2.1 step 2).
     * shm_create writes *out only on success; a negative ShmError is
     * returned as-is. */
    int shm_rc = shm_create(MASTER_SHM_NAME, MASTER_SHM_ACCOUNT_CAP, &out->shm);
    if (shm_rc != SHM_OK) {
        close(listen_fd);
        out->listen_fd = -1;
        return shm_rc;
    }

    /* Block SIGINT/SIGTERM so they surface on signal_fd instead of killing
     * the process; threads created afterwards inherit this mask. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &mask, NULL) < 0) {
        int err = errno;
        master_stop(out);
        return -err;
    }

    int signal_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signal_fd < 0) {
        int err = errno;
        master_stop(out);
        return -err;
    }
    out->signal_fd = signal_fd;

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        int err = errno;
        master_stop(out);
        return -err;
    }
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev) < 0) {
        int err = errno;
        master_stop(out);
        return -err;
    }
    ev.data.fd = signal_fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, signal_fd, &ev) < 0) {
        int err = errno;
        master_stop(out);
        return -err;
    }
    out->epfd = epfd;

    return 0;
}

int master_run(Master *m) {
    struct epoll_event evs[16];
    for (;;) {
        int n = epoll_wait(m->epfd, evs, 16, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        for (int i = 0; i < n; i++) {
            if (evs[i].data.fd == m->signal_fd) {
                /* SIGINT/SIGTERM: graceful shutdown. */
                return 0;
            }
            /* listen_fd readable: accept and immediately close the
             * connection. fd dispatch to workers is a later unit. */
            int client_fd = accept4(m->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (client_fd < 0) {
                if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) continue;
                return -errno;
            }
            close(client_fd);
        }
    }
}

void master_stop(Master *m) {
    if (m->shm != NULL) {
        shm_detach(m->shm);
        shm_destroy(MASTER_SHM_NAME);
        m->shm = NULL;
    }
    if (m->listen_fd >= 0) {
        close(m->listen_fd);
        m->listen_fd = -1;
    }
    if (m->signal_fd >= 0) {
        close(m->signal_fd);
        m->signal_fd = -1;
    }
    if (m->epfd >= 0) {
        close(m->epfd);
        m->epfd = -1;
    }
}
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "master.h"

#include "worker.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

int master_start(const char *host, uint16_t port, int n_workers, Master *out) {
    out->listen_fd = -1;
    out->signal_fd = -1;
    out->epfd = -1;
    out->shm = NULL;
    out->n_workers = 0;
    out->worker_pids = NULL;
    out->worker_udss = NULL;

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

    /* --- fork workers (docs/server.md §2.1 steps 3-4) ---
     * Each worker gets one socketpair; the parent keeps the master end,
     * the child keeps the other end and runs the worker loop. Worker UDS
     * master ends are NOT added to epoll yet: broadcast routing and
     * worker-death detection belong to the fd-dispatch unit. */
    int n = n_workers;
    if (n <= 0) {
        long auto_n = sysconf(_SC_NPROCESSORS_ONLN);
        n = (auto_n > 0) ? (int)auto_n : 1;
    }

    if (n > 0) {
        out->worker_pids = calloc((size_t)n, sizeof(pid_t));
        out->worker_udss = calloc((size_t)n, sizeof(int));
        if (out->worker_pids == NULL || out->worker_udss == NULL) {
            free(out->worker_pids);
            free(out->worker_udss);
            out->worker_pids = NULL;
            out->worker_udss = NULL;
            master_stop(out); /* release shm + fds */
            return -ENOMEM;
        }

        for (int i = 0; i < n; i++) {
            int sv[2];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
                int err = errno;
                master_stop(out); /* reap forked workers, release all */
                return -err;
            }
            out->worker_udss[i] = sv[0];

            pid_t pid = fork();
            if (pid < 0) {
                int err = errno;
                close(sv[0]);
                close(sv[1]);
                master_stop(out);
                return -err;
            }
            if (pid == 0) {
                /* Child: keep only sv[1]. Close every parent-end fd it
                 * inherited (its own pair's sv[0] plus all previous
                 * pairs') and everything else the Master owns. */
                for (int j = 0; j <= i; j++) {
                    close(out->worker_udss[j]);
                }
                close(out->listen_fd);
                close(out->signal_fd);
                close(out->epfd);
                Worker w;
                if (worker_start(sv[1], &w) != 0) _exit(2);
                _exit(worker_run(&w) == 0 ? 0 : 3);
            }
            out->worker_pids[i] = pid;
            out->n_workers = i + 1;
        }
    }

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
    /* Workers first: closing a master end makes the child's worker_run
     * see EOF and exit; waitpid then reaps. Blocking is intentional —
     * a hung worker must surface, not be masked by a timeout. */
    if (m->worker_udss != NULL) {
        for (int i = 0; i < m->n_workers; i++) {
            close(m->worker_udss[i]);
        }
        for (int i = 0; i < m->n_workers; i++) {
            int rc;
            do {
                rc = waitpid(m->worker_pids[i], NULL, 0);
            } while (rc < 0 && errno == EINTR);
        }
        free(m->worker_pids);
        free(m->worker_udss);
        m->worker_pids = NULL;
        m->worker_udss = NULL;
        m->n_workers = 0;
    }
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
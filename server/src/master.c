#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "master.h"

#include "worker.h"
#include "ipc.h"
#include "db.h"
#include "writer.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* Automatic per-worker cap (docs/server.md §2.5):
 * min(4096, RLIMIT_NOFILE - 32). */
static int default_per_worker_cap(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return 4096;
    long cap = (long)rl.rlim_cur - 32;
    if (cap > 4096) cap = 4096;
    return cap > 0 ? (int)cap : 1;
}

/* Quota counters never go negative: a stale close notification for an
 * already-dead worker (event ③ raced event ②) clamps at 0. */
static int master_has_room(const Master *m) {
    for (int i = 0; i < m->n_workers; i++) {
        if (m->worker_alive[i] && m->assigned[i] < (uint32_t)m->per_worker_cap) {
            return 1;
        }
    }
    return 0;
}

static int master_any_alive(const Master *m) {
    for (int i = 0; i < m->n_workers; i++) {
        if (m->worker_alive[i]) return 1;
    }
    return 0;
}

/* Fork the Writer process and create the Worker-shared message queue
 * (docs/writer.md §8.1). Must run before the Workers are forked so they
 * inherit the send end. On success out->writer_pid / out->writer_fd are set
 * and the parent has closed its copy of the receive end. */
static int start_writer(Master *out) {
    int wq[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, wq) < 0) {
        return -errno;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(wq[0]);
        close(wq[1]);
        return -err;
    }
    if (pid == 0) {
        /* Child: keep only the receive end; drop everything the Master owns. */
        close(wq[0]);
        close(out->listen_fd);
        close(out->signal_fd);
        close(out->epfd);

        Db *wdb = NULL; /* a sqlite connection must be opened after fork */
        if (db_open(MASTER_DB_PATH, &wdb) != DB_OK) _exit(2);
        Writer w;
        if (writer_init(&w, wq[1], wdb, 0, 0) != WRITER_OK) _exit(2);
        int rc = writer_run(&w); /* returns once every sender has closed */
        db_close(wdb);
        _exit(rc == WRITER_OK ? 0 : 3);
    }

    close(wq[1]);
    out->writer_pid = pid;
    out->writer_fd = wq[0];
    return 0;
}

int master_start(const char *host, uint16_t port, int n_workers,
                 int per_worker_cap, Master *out) {
    out->listen_fd = -1;
    out->signal_fd = -1;
    out->epfd = -1;
    out->shm = NULL;
    out->n_workers = 0;
    out->worker_pids = NULL;
    out->worker_udss = NULL;
    out->per_worker_cap = (per_worker_cap > 0)
                             ? per_worker_cap : default_per_worker_cap();
    out->assigned = NULL;
    out->rr_next = 0;
    out->worker_alive = NULL;
    out->listen_paused = 0;
    out->uds_rx = NULL;
    out->uds_rxlen = NULL;
    out->writer_pid = -1;
    out->writer_fd = -1;
    out->worker_bcast = NULL;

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

    /* Seed total_rooms from the DB (docs/server.md §2.1 startup seeding).
     * The connection lives only for this block: the Master holds no DB at
     * runtime, and a sqlite connection must not cross fork(). */
    {
        Db *sdb = NULL;
        uint32_t rooms = 0;
        if (db_open(MASTER_DB_PATH, &sdb) != DB_OK) {
            master_stop(out);
            return -EIO;
        }
        if (db_init_schema(sdb) != DB_OK ||
            db_count_rooms(sdb, &rooms) != DB_OK) {
            db_close(sdb);
            master_stop(out);
            return -EIO;
        }
        db_close(sdb);
        out->shm->total_rooms = rooms; /* no other process exists yet */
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
     * the child keeps the other end and runs the worker loop. The master
     * ends join the epoll set here: master_run reads close notifications
     * (event ②) and worker-death EOF (event ③) from them. */
    /* Writer first: the Workers forked below inherit the queue's send end. */
    int wrc = start_writer(out);
    if (wrc < 0) {
        master_stop(out);
        return wrc;
    }

    int n = n_workers;
    if (n <= 0) {
        long auto_n = sysconf(_SC_NPROCESSORS_ONLN);
        n = (auto_n > 0) ? (int)auto_n : 1;
    }

    if (n > 0) {
        out->worker_pids = calloc((size_t)n, sizeof(pid_t));
        out->worker_udss = calloc((size_t)n, sizeof(int));
        out->worker_bcast = calloc((size_t)n, sizeof(int));
        out->assigned = calloc((size_t)n, sizeof(uint32_t));
        out->worker_alive = calloc((size_t)n, sizeof(unsigned char));
        out->uds_rx = calloc((size_t)n, MASTER_UDS_RX_CAP);
        out->uds_rxlen = calloc((size_t)n, sizeof(size_t));
        if (out->worker_pids == NULL || out->worker_udss == NULL ||
            out->worker_bcast == NULL ||
            out->assigned == NULL || out->worker_alive == NULL ||
            out->uds_rx == NULL || out->uds_rxlen == NULL) {
            free(out->worker_pids);
            free(out->worker_udss);
            free(out->worker_bcast);
            free(out->assigned);
            free(out->worker_alive);
            free(out->uds_rx);
            free(out->uds_rxlen);
            out->worker_pids = NULL;
            out->worker_udss = NULL;
            out->worker_bcast = NULL;
            out->assigned = NULL;
            out->worker_alive = NULL;
            out->uds_rx = NULL;
            out->uds_rxlen = NULL;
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
            int bv[2]; /* broadcast channel, docs/broadcast.md */
            if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, bv) < 0) {
                int err = errno;
                close(sv[0]);
                close(sv[1]);
                master_stop(out);
                return -err;
            }
            out->worker_udss[i] = sv[0];
            out->worker_bcast[i] = bv[0];
            out->worker_alive[i] = 1;

            pid_t pid = fork();
            if (pid < 0) {
                int err = errno;
                out->worker_alive[i] = 0;
                close(sv[0]);
                close(sv[1]);
                close(bv[0]);
                close(bv[1]);
                master_stop(out);
                return -err;
            }
            if (pid == 0) {
                /* Child: keep only sv[1]. Close every parent-end fd it
                 * inherited (its own pair's sv[0] plus all previous
                 * pairs') and everything else the Master owns. */
                for (int j = 0; j <= i; j++) {
                    close(out->worker_udss[j]);
                    close(out->worker_bcast[j]);
                }
                close(bv[0]);
                close(out->listen_fd);
                close(out->signal_fd);
                close(out->epfd);

                /* Build the business context (docs/worker_integration.md
                 * §2.4): attach the Master's shm region, open a private
                 * DB connection (WAL), then hand over to the Worker. */
                shm_global_t *wshm = NULL;
                if (shm_attach(MASTER_SHM_NAME, &wshm) != SHM_OK) _exit(2);
                Db *wdb = NULL;
                if (db_open(MASTER_DB_PATH, &wdb) != DB_OK) _exit(2);
                db_init_schema(wdb);

                Worker w;
                DispatchCtx ctx;
                ctx.client_fd = -1;
                ctx.writer_fd = out->writer_fd; /* inherited send end */
                ctx.bcast_fd = bv[1]; /* worker_start owns it */
                ctx.db = wdb;
                ctx.shm = wshm;
                ctx.sessions = &w.sessions; /* worker_start validates */
                if (worker_start(sv[1], &ctx, &w) != 0) _exit(2);
                _exit(worker_run(&w) == 0 ? 0 : 3);
            }
            out->worker_pids[i] = pid;
            out->n_workers = i + 1;

            /* The parent must NOT keep sv[1]: with the peer end still
             * open by us, a dead worker's exit would never surface as
             * EOF on sv[0] (event ③ would never fire) — and it leaks
             * one fd per worker. */
            close(sv[1]);
            close(bv[1]);

            /* Watch this Worker's UDS for close notifications and EOF. */
            struct epoll_event wev;
            wev.events = EPOLLIN;
            wev.data.fd = sv[0];
            if (epoll_ctl(out->epfd, EPOLL_CTL_ADD, sv[0], &wev) < 0) {
                int err = errno;
                out->worker_alive[i] = 0;
                master_stop(out);
                return -err;
            }
            wev.data.fd = bv[0];
            if (epoll_ctl(out->epfd, EPOLL_CTL_ADD, bv[0], &wev) < 0) {
                int err = errno;
                master_stop(out);
                return -err;
            }
        }
    }

    /* Every Worker holds its own copy of the send end; the Master never
     * sends, and keeping its copy would stop the Writer from ever seeing
     * EOF at shutdown. */
    if (out->writer_fd >= 0) {
        close(out->writer_fd);
        out->writer_fd = -1;
    }

    return 0;
}

int master_relay_broadcast(const Master *m, int from_idx,
                           const uint8_t *buf, size_t len) {
    int delivered = 0;
    for (int i = 0; i < m->n_workers; i++) {
        if (i == from_idx || !m->worker_alive[i]) continue;
        /* MSG_DONTWAIT: a clogged Worker loses this broadcast; the Master
         * must never block on one slow Worker. */
        if (send(m->worker_bcast[i], buf, len, MSG_DONTWAIT) == (ssize_t)len) {
            delivered++;
        }
    }
    return delivered;
}

int master_pick_worker(const Master *m) {
    int n = m->n_workers;
    if (n <= 0) return -1;

    /* Forward scan from rr_next; among equal counts the first met wins
     * (strict < keeps the earlier scan position, docs/server.md §2.6). */
    int best = -1;
    for (int s = 0; s < n; s++) {
        int i = (m->rr_next + s) % n;
        if (!m->worker_alive[i]) continue;
        if (best < 0 || m->assigned[i] < m->assigned[best]) best = i;
    }
    if (best < 0) return -1; /* no alive worker */
    if (m->assigned[best] >= (uint32_t)m->per_worker_cap) return -1;
    return best;
}

/* Sends one client fd to a Worker over SCM_RIGHTS (§2.2). The UDS is a
 * stream: control data rides along with payload bytes, so one dummy byte
 * is sent (the Worker ignores payloads it carries no fd for). */
static int dispatch_fd(int uds_fd, int client_fd) {
    struct msghdr msg;
    struct cmsghdr *cm;
    char ctrl[CMSG_SPACE(sizeof(int))];
    unsigned char dummy = 0;
    struct iovec iov = { .iov_base = &dummy, .iov_len = sizeof(dummy) };

    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof(ctrl);

    cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &client_fd, sizeof(int));

    return sendmsg(uds_fd, &msg, 0) >= 0 ? 0 : -errno;
}

/* Re-adds listen_fd to the epoll set once some worker can take work:
 * either a quota slot freed up, or no worker is alive at all (then new
 * connections are dropped instead of jamming the backlog forever). */
static void master_resume_listen(Master *m) {
    if (!m->listen_paused) return;
    if (!master_has_room(m) && master_any_alive(m)) return;
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = m->listen_fd;
    if (epoll_ctl(m->epfd, EPOLL_CTL_ADD, m->listen_fd, &ev) == 0) {
        m->listen_paused = 0;
    }
}

/* Stops accepting: the listen backlog absorbs new connections (§2.5). */
static void master_pause_listen(Master *m) {
    if (m->listen_paused) return;
    epoll_ctl(m->epfd, EPOLL_CTL_DEL, m->listen_fd, NULL);
    m->listen_paused = 1;
}

/* Handles one readable event on a Worker UDS: consumes close
 * notifications (event ②), detecting Worker death on EOF or hard error
 * (event ③). The UDS fds are blocking; epoll is level-triggered, so one
 * recv per wakeup suffices — leftover bytes keep the fd readable and
 * epoll fires again. idx is the worker index. */
static void master_handle_worker_uds(Master *m, int idx) {
    int uds_fd = m->worker_udss[idx];
    unsigned char *rx = m->uds_rx + (size_t)idx * MASTER_UDS_RX_CAP;
    size_t *rxlen = &m->uds_rxlen[idx];

    ssize_t r = recv(uds_fd, rx + *rxlen, MASTER_UDS_RX_CAP - *rxlen, 0);
    if (r == 0) goto dead; /* EOF: the Worker process is gone */
    if (r < 0) {
        if (errno == EAGAIN || errno == EINTR) return; /* spurious wakeup */
        goto dead; /* hard error on a socketpair: treat as death */
    }
    *rxlen += (size_t)r;

    /* The UDS is a stream: only parse complete worker_msg_t structs. */
    while (*rxlen >= sizeof(worker_msg_t)) {
        worker_msg_t msg;
        memcpy(&msg, rx, sizeof(msg));
        if (msg.type == WORKER_MSG_CONNECTIONS_CLOSED) {
            uint32_t cur = m->assigned[idx];
            m->assigned[idx] =
                (msg.count >= cur) ? 0 : cur - msg.count;
        }
        size_t rest = *rxlen - sizeof(worker_msg_t);
        memmove(rx, rx + sizeof(worker_msg_t), rest);
        *rxlen = rest;
    }
    if (*rxlen == MASTER_UDS_RX_CAP) {
        /* Peer spewing junk: drop the buffer, quota self-heals via
         * event ③ if the peer is truly broken. */
        *rxlen = 0;
    }
    master_resume_listen(m);
    return;

dead:
    m->worker_alive[idx] = 0;
    m->assigned[idx] = 0;
    *rxlen = 0;
    epoll_ctl(m->epfd, EPOLL_CTL_DEL, uds_fd, NULL);
    close(uds_fd);
    if (m->worker_bcast[idx] >= 0) {
        epoll_ctl(m->epfd, EPOLL_CTL_DEL, m->worker_bcast[idx], NULL);
        close(m->worker_bcast[idx]);
        m->worker_bcast[idx] = -1;
    }
    /* The pid stays in worker_pids: master_stop reaps it there. The fd
     * slot keeps its stale value but worker_alive gates every use. */
    master_resume_listen(m);
}

/* Maps a ready Worker UDS fd to its worker index, or -1. */
static int master_worker_index(const Master *m, int fd) {
    for (int i = 0; i < m->n_workers; i++) {
        if (m->worker_udss[i] == fd && m->worker_alive[i]) return i;
    }
    return -1;
}

/* Maps a ready broadcast fd to its worker index, or -1. */
static int master_bcast_index(const Master *m, int fd) {
    for (int i = 0; i < m->n_workers; i++) {
        if (m->worker_bcast[i] == fd && m->worker_alive[i]) return i;
    }
    return -1;
}

/* A Worker wrote a broadcast datagram: relay it to the others. Drains up to a
 * bounded batch per wakeup so one chatty Worker cannot starve the rest. */
static void master_handle_bcast(Master *m, int idx) {
    static uint8_t buf[IPC_BCAST_MAX];
    for (int k = 0; k < 16; k++) {
        ssize_t r = recv(m->worker_bcast[idx], buf, sizeof(buf), MSG_DONTWAIT);
        if (r <= 0) {
            /* EAGAIN: drained. EOF/error: the Worker is gone; its control
             * UDS reports the death (event 3), nothing to do here. */
            if (r == 0) {
                epoll_ctl(m->epfd, EPOLL_CTL_DEL, m->worker_bcast[idx], NULL);
            }
            return;
        }
        master_relay_broadcast(m, idx, buf, (size_t)r);
    }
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
            int fd = evs[i].data.fd;

            if (fd == m->signal_fd) {
                /* Drain the signalfd before exiting: Linux returns an
                 * unread siginfo to the process pending set when the
                 * signalfd is closed, and the next signalfd (a later
                 * master_start, e.g. in tests or a restart) would then
                 * see this stale signal as an immediate shutdown. */
                struct signalfd_siginfo si;
                while (read(m->signal_fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
                    /* keep draining until EAGAIN */
                }
                /* SIGINT/SIGTERM: graceful shutdown. */
                return 0;
            }

            int widx = master_worker_index(m, fd);
            if (widx >= 0) {
                master_handle_worker_uds(m, widx);
                continue;
            }
            int bidx = master_bcast_index(m, fd);
            if (bidx >= 0) {
                master_handle_bcast(m, bidx);
                continue;
            }

            /* listen_fd readable: pick a worker first — when everyone is
             * at cap the Master must NOT accept, so the backlog absorbs
             * the storm (§2.5). */
            int best = master_pick_worker(m);
            if (best < 0) {
                if (!master_any_alive(m)) {
                    /* No worker can own any fd: drop connections. */
                    int orphan = accept4(m->listen_fd, NULL, NULL,
                                         SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (orphan >= 0) close(orphan);
                    else if (!(errno == EAGAIN || errno == EINTR ||
                               errno == ECONNABORTED)) return -errno;
                } else {
                    master_pause_listen(m);
                }
                continue;
            }

            int client_fd =
                accept4(m->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (client_fd < 0) {
                if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }
                return -errno;
            }

            int rc = dispatch_fd(m->worker_udss[best], client_fd);
            close(client_fd); /* SCM_RIGHTS copied the fd; Master keeps none */
            if (rc == 0) {
                m->assigned[best]++;
                m->rr_next = (best + 1) % m->n_workers;
            } else {
                /* Dispatch failed: the client is closed above and the
                 * counter was not incremented. Per §2.4 the counter is
                 * load-balancing state, not correctness state. */
            }
        }
    }
}

void master_stop(Master *m) {
    /* Workers first: closing a master end makes the child's worker_run
     * see EOF and exit; waitpid then reaps. Blocking is intentional —
     * a hung worker must surface, not be masked by a timeout. Workers
     * already detected dead (event ③) had their UDS closed and are
     * skipped here; their pids are still reaped. */
    if (m->worker_udss != NULL) {
        for (int i = 0; i < m->n_workers; i++) {
            if (m->worker_alive[i]) close(m->worker_udss[i]);
            if (m->worker_bcast != NULL && m->worker_bcast[i] >= 0) {
                close(m->worker_bcast[i]);
                m->worker_bcast[i] = -1;
            }
        }
        for (int i = 0; i < m->n_workers; i++) {
            int rc;
            do {
                rc = waitpid(m->worker_pids[i], NULL, 0);
            } while (rc < 0 && errno == EINTR);
        }
        free(m->worker_pids);
        free(m->worker_udss);
        free(m->worker_bcast);
        free(m->assigned);
        free(m->worker_alive);
        free(m->uds_rx);
        free(m->uds_rxlen);
        m->worker_pids = NULL;
        m->worker_udss = NULL;
        m->worker_bcast = NULL;
        m->assigned = NULL;
        m->worker_alive = NULL;
        m->uds_rx = NULL;
        m->uds_rxlen = NULL;
        m->n_workers = 0;
        m->rr_next = 0;
        m->listen_paused = 0;
    }
    /* Writer last (docs/writer.md §8.2): once the Workers are reaped every
     * send end is closed, so the Writer sees EOF, drains its batch and
     * exits. Blocking waitpid on purpose: a stuck Writer must surface. */
    if (m->writer_fd >= 0) {
        close(m->writer_fd);
        m->writer_fd = -1;
    }
    if (m->writer_pid > 0) {
        int rc;
        do {
            rc = waitpid(m->writer_pid, NULL, 0);
        } while (rc < 0 && errno == EINTR);
        m->writer_pid = -1;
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
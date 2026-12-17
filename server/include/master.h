#ifndef CHAT_MASTER_H
#define CHAT_MASTER_H

#include "shm.h"

#include <stddef.h> /* size_t */
#include <stdint.h>
#include <sys/types.h> /* pid_t */

/* Shared-memory region owned by the Master (docs/server.md §2.1 step 2,
 * §4.1): fixed name and account capacity for the block table. */
#define MASTER_SHM_NAME        "/chat_shm"
#define MASTER_SHM_ACCOUNT_CAP 65536U

/* SQLite file each Worker opens after fork (WAL mode: concurrent
 * connections to one file are fine; docs/worker_integration.md §2.4). */
#define MASTER_DB_PATH         "./build/chat.db"

/* Accumulation cap for one Worker's UDS receive buffer: worker_msg_t is
 * 8 bytes, so this only guards against a misbehaving peer. */
#define MASTER_UDS_RX_CAP 64

/* Handle holding all resources owned by the Master. */
typedef struct {
    int listen_fd;      /* listening socket */
    int signal_fd;      /* signalfd(SIGINT|SIGTERM) */
    int epfd;           /* epoll fd */
    shm_global_t *shm;  /* mapped shared-memory region, NULL when absent */
    int n_workers;      /* forked worker processes */
    pid_t *worker_pids; /* n_workers child pids, NULL when none */
    int *worker_udss;   /* n_workers master-end socketpair fds, NULL when none */

    /* --- quota state (docs/server.md §2.4-§2.6) --- */
    int per_worker_cap;         /* admission cap per worker (§2.5) */
    uint32_t *assigned;         /* n_workers: current quota occupancy */
    int rr_next;                /* round-robin pointer for tie-break (§2.6) */
    unsigned char *worker_alive;/* n_workers: 1 while the process is presumed alive */
    int listen_paused;          /* listen_fd removed from epoll: all workers at cap */
    unsigned char *uds_rx;      /* n_workers * MASTER_UDS_RX_CAP bytes */
    size_t *uds_rxlen;          /* n_workers: unread bytes per Worker UDS */

    /* --- Writer process (docs/writer.md §8) --- */
    pid_t writer_pid;           /* -1 when no Writer was forked */
    int writer_fd;              /* Master's copy of the queue send end; closed
                                 * once every Worker is forked; -1 otherwise */

    /* --- broadcast channels (docs/broadcast.md) --- */
    int *worker_bcast;          /* n_workers master-end SEQPACKET fds (-1 once
                                 * closed) */
} Master;

/* Creates the listen socket (SO_REUSEADDR), the shared-memory region
 * (MASTER_SHM_NAME, zero-initialized), signalfd for SIGINT/SIGTERM and
 * the epoll set, then forks n_workers worker processes (docs/server.md
 * §2.1 steps 1-4). n_workers <= 0 selects the automatic count:
 * sysconf(_SC_NPROCESSORS_ONLN) (see §2.5).
 *
 * Must be called before any thread is created: workers are forked here.
 * host: IPv4 dotted string (e.g. "0.0.0.0" or "127.0.0.1"); port: TCP port.
 * per_worker_cap <= 0 selects the automatic cap (§2.5):
 * min(4096, RLIMIT_NOFILE - 32).
 * On success returns 0 and fills *out; on failure returns a negative error
 * code, reaps any forked workers and releases all resources. */
int master_start(const char *host, uint16_t port, int n_workers,
                 int per_worker_cap, Master *out);

/* Picks the Worker for the next dispatched fd (docs/server.md §2.6):
 * smallest assigned[i] among alive workers, ties broken by a forward scan
 * from rr_next (first met wins). Pure: reads counter state only, never
 * mutates it and never touches file descriptors.
 * Returns the worker index, or -1 when every alive worker is at
 * per_worker_cap (stop dispatching; the listen backlog absorbs new
 * connections, §2.5) or no worker is alive. */
/* Relay one broadcast datagram received from Worker `from_idx` to every other
 * alive Worker (MSG_DONTWAIT: a full channel drops the datagram for that
 * Worker, the Master never blocks). Returns the number of Workers it was
 * delivered to. */
int master_relay_broadcast(const Master *m, int from_idx,
                           const uint8_t *buf, size_t len);

int master_pick_worker(const Master *m);

/* Runs the epoll loop: accepts incoming connections and dispatches each
 * client fd to a Worker via SCM_RIGHTS (§2.2), tracks the quota counters
 * via close notifications (event ②) and worker-death EOF (event ③), and
 * exits gracefully on SIGINT/SIGTERM. Returns 0 on graceful shutdown,
 * negative on fatal error. */
int master_run(Master *m);

/* Shuts everything down: closes each worker's UDS master end so its
 * worker_run sees EOF, reaps all workers with waitpid (blocking), then
 * releases the shm region and all fds. Idempotent. */
void master_stop(Master *m);

#endif /* CHAT_MASTER_H */
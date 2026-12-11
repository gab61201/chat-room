#ifndef CHAT_MASTER_H
#define CHAT_MASTER_H

#include "shm.h"

#include <stdint.h>
#include <sys/types.h> /* pid_t */

/* Shared-memory region owned by the Master (docs/server.md §2.1 step 2,
 * §4.1): fixed name and account capacity for the block table. */
#define MASTER_SHM_NAME        "/chat_shm"
#define MASTER_SHM_ACCOUNT_CAP 1024U

/* Handle holding all resources owned by the Master. */
typedef struct {
    int listen_fd;      /* listening socket */
    int signal_fd;      /* signalfd(SIGINT|SIGTERM) */
    int epfd;           /* epoll fd */
    shm_global_t *shm;  /* mapped shared-memory region, NULL when absent */
    int n_workers;      /* forked worker processes */
    pid_t *worker_pids; /* n_workers child pids, NULL when none */
    int *worker_udss;   /* n_workers master-end socketpair fds, NULL when none */
} Master;

/* Creates the listen socket (SO_REUSEADDR), the shared-memory region
 * (MASTER_SHM_NAME, zero-initialized), signalfd for SIGINT/SIGTERM and
 * the epoll set, then forks n_workers worker processes (docs/server.md
 * §2.1 steps 1-4). n_workers <= 0 selects the automatic count:
 * sysconf(_SC_NPROCESSORS_ONLN) (see §2.5).
 *
 * Must be called before any thread is created: workers are forked here.
 * host: IPv4 dotted string (e.g. "0.0.0.0" or "127.0.0.1"); port: TCP port.
 * On success returns 0 and fills *out; on failure returns a negative error
 * code, reaps any forked workers and releases all resources. */
int master_start(const char *host, uint16_t port, int n_workers, Master *out);

/* Runs the epoll loop: accepts and immediately closes incoming connections
 * (fd dispatch is a later unit); exits gracefully on SIGINT/SIGTERM.
 * Returns 0 on graceful shutdown, negative on fatal error. */
int master_run(Master *m);

/* Shuts everything down: closes each worker's UDS master end so its
 * worker_run sees EOF, reaps all workers with waitpid (blocking), then
 * releases the shm region and all fds. Idempotent. */
void master_stop(Master *m);

#endif /* CHAT_MASTER_H */
#ifndef CHAT_MASTER_H
#define CHAT_MASTER_H

#include "shm.h"

#include <stdint.h>

/* Shared-memory region owned by the Master (docs/server.md §2.1 step 2,
 * §4.1): fixed name and account capacity for the block table. */
#define MASTER_SHM_NAME        "/chat_shm"
#define MASTER_SHM_ACCOUNT_CAP 1024U

/* Handle holding all resources owned by the Master skeleton. */
typedef struct {
    int listen_fd;      /* listening socket */
    int signal_fd;      /* signalfd(SIGINT|SIGTERM) */
    int epfd;           /* epoll fd */
    shm_global_t *shm;  /* mapped shared-memory region, NULL when absent */
} Master;

/* Creates the listen socket (SO_REUSEADDR), the shared-memory region
 * (MASTER_SHM_NAME, zero-initialized), signalfd for SIGINT/SIGTERM, and
 * the epoll set. Signals are blocked process-wide first so they are
 * delivered to signal_fd.
 * host: IPv4 dotted string (e.g. "0.0.0.0" or "127.0.0.1"); port: TCP port.
 * On success returns 0 and fills *out; on failure returns a negative error
 * code and releases any partially acquired resources. */
int master_start(const char *host, uint16_t port, Master *out);

/* Runs the epoll loop: accepts and immediately closes incoming connections
 * (fd dispatch is a later unit); exits gracefully on SIGINT/SIGTERM.
 * Returns 0 on graceful shutdown, negative on fatal error. */
int master_run(Master *m);

/* Closes all fds held by the handle. Idempotent. */
void master_stop(Master *m);

#endif /* CHAT_MASTER_H */
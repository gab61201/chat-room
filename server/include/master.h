#ifndef CHAT_MASTER_H
#define CHAT_MASTER_H

#include <stdint.h>

/* Handle holding all fds owned by the Master skeleton. */
typedef struct {
    int listen_fd; /* listening socket */
    int signal_fd; /* signalfd(SIGINT|SIGTERM) */
    int epfd;      /* epoll fd */
} Master;

/* Creates the listen socket (SO_REUSEADDR), signalfd for SIGINT/SIGTERM,
 * and the epoll set. Signals are blocked process-wide first so they are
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
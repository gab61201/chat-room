#ifndef CHAT_WORKER_H
#define CHAT_WORKER_H

/* Worker process skeleton (docs/server.md §1, §3.1).
 *
 * Owns one end of a socketpair with the Master and an epoll set watching
 * it. The skeleton loop discards inbound bytes; EOF from the peer (Master
 * closing its end at shutdown, or the peer process dying) ends the loop
 * with a graceful exit. Packet parsing, business logic and heartbeats are
 * later units.
 */

typedef struct {
    int uds_fd; /* socketpair end owned by this Worker */
    int epfd;   /* epoll fd watching uds_fd */
} Worker;

/* Takes ownership of uds_fd and builds the epoll set watching EPOLLIN.
 * Returns 0 on success; on failure releases the fds and returns a
 * negative errno-style code. */
int worker_start(int uds_fd, Worker *out);

/* Runs the epoll loop until the peer end hits EOF.
 * Returns 0 on graceful exit (EOF), negative on fatal error. */
int worker_run(Worker *w);

/* Closes uds_fd and epfd. Idempotent. */
void worker_stop(Worker *w);

#endif /* CHAT_WORKER_H */
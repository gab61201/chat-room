#ifndef CHAT_WORKER_H
#define CHAT_WORKER_H

/* Worker process (docs/server.md §1, §3.1).
 *
 * Owns one end of a socketpair with the Master and an epoll set. The UDS
 * carries Master->Worker SCM_RIGHTS client-fd dispatches; received client
 * fds join the same epoll set. When a client connection hits EOF (or a
 * hard error), the Worker closes it and reports the close count to the
 * Master over the UDS (docs/server.md §2.4 event ②; message format in
 * ipc.h). EOF on the UDS itself (Master shutdown or death) ends the loop.
 *
 * Received client bytes are discarded for now: packet parsing, business
 * logic and heartbeats are later units.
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
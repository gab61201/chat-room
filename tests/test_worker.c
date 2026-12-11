#define _POSIX_C_SOURCE 200809L

#include "ipc.h"
#include "worker.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

/* --- helpers --- */

/* Forks a child that owns own_fd (closes other_fd), runs the worker loop
 * and exits with worker_run's status: 0 = graceful, 2 = start failed,
 * 3 = run failed. Returns the child pid. */
static pid_t fork_worker(int own_fd, int other_fd) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(other_fd); /* not ours */
        Worker w;
        if (worker_start(own_fd, &w) != 0) _exit(2);
        _exit(worker_run(&w) == 0 ? 0 : 3);
    }
    return pid;
}

static void reap_ok(pid_t pid) {
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0);
}

/* --- "master simulator" helpers --- */

/* Send one fd over a UDS via SCM_RIGHTS. The 1-byte dummy payload is
 * required: control data without payload data may not wake the receiver
 * on SOCK_STREAM. */
static void send_fd(int uds, int fd) {
    struct msghdr msg;
    struct iovec iov;
    char dummy = 'x';
    char ctrl[CMSG_SPACE(sizeof(int))];
    struct cmsghdr *cm;

    memset(&msg, 0, sizeof(msg));
    memset(ctrl, 0, sizeof(ctrl));
    iov.iov_base = &dummy;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof(ctrl);

    cm = CMSG_FIRSTHDR(&msg);
    assert(cm != NULL);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(int));

    assert(sendmsg(uds, &msg, 0) == 1);
}

/* Read one worker_msg_t, accumulating partial reads. Fails the test on
 * timeout (1 s) or EOF: the worker never sent the message. */
static void read_msg(int uds, worker_msg_t *out) {
    struct timeval tv = {1, 0};
    assert(setsockopt(uds, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);

    unsigned char *p = (unsigned char *)out;
    size_t left = sizeof(*out);
    while (left > 0) {
        ssize_t n = read(uds, p, left);
        assert(n > 0); /* timeout or EOF: worker never sent it */
        p += n;
        left -= (size_t)n;
    }
}

/* --- slice 1: peer closing the socketpair (EOF) shuts the worker down --- */

static void test_eof_shuts_worker_down(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork_worker(sv[1], sv[0]);
    close(sv[1]); /* parent's copy of the child's end */
    close(sv[0]); /* closing the last peer end -> child sees EOF */

    reap_ok(pid);
}

/* --- slice 2: inbound data does not break the loop; EOF still ends it --- */

static void test_data_then_eof_shuts_worker_down(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork_worker(sv[1], sv[0]);
    close(sv[1]);

    const char msg[] = "hello";
    assert(write(sv[0], msg, sizeof(msg)) == (ssize_t)sizeof(msg));

    close(sv[0]); /* EOF after the data */

    reap_ok(pid);
}

/* --- slice 3: worker_stop releases fds and is idempotent --- */

static void test_stop_releases_fds_and_is_idempotent(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    Worker w;
    assert(worker_start(sv[1], &w) == 0);
    worker_stop(&w);
    assert(w.uds_fd == -1 && w.epfd == -1);
    worker_stop(&w); /* idempotent */

    close(sv[0]);
}

/* --- slice 4: worker receives a dispatched fd; client EOF -> close notice --- */

static void test_receive_fd_and_notify_on_close(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    /* Fork first: the child must not inherit the simulated client fds. */
    pid_t pid = fork_worker(sv[1], sv[0]);
    close(sv[1]);

    /* Simulated client connection; the test keeps client[1] as the client. */
    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(sv[0], client[0]);
    close(client[0]); /* parent's copy; the worker now owns it */

    /* Client disconnects -> worker sees EOF -> notifies the Master. */
    close(client[1]);

    worker_msg_t msg;
    read_msg(sv[0], &msg);
    assert(msg.type == WORKER_MSG_CONNECTIONS_CLOSED);
    assert(msg.count == 1);

    close(sv[0]); /* Master channel EOF: worker exits cleanly */
    reap_ok(pid);
}

/* --- slice 5: inbound data on a client fd is discarded; loop survives --- */

static void test_client_data_discarded_then_notify(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork_worker(sv[1], sv[0]);
    close(sv[1]);

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(sv[0], client[0]);
    close(client[0]);

    const char hello[] = "hello";
    assert(write(client[1], hello, sizeof(hello)) == (ssize_t)sizeof(hello));

    close(client[1]); /* EOF after data: still exactly one notice */

    worker_msg_t msg;
    read_msg(sv[0], &msg);
    assert(msg.type == WORKER_MSG_CONNECTIONS_CLOSED);
    assert(msg.count == 1);

    close(sv[0]);
    reap_ok(pid);
}

/* --- slice 6: two concurrent client fds; each close notifies once --- */

static void test_two_clients_notify_per_close(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork_worker(sv[1], sv[0]);
    close(sv[1]);

    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    send_fd(sv[0], a[0]);
    close(a[0]);
    send_fd(sv[0], b[0]);
    close(b[0]);

    close(a[1]);
    worker_msg_t m1;
    read_msg(sv[0], &m1);
    assert(m1.type == WORKER_MSG_CONNECTIONS_CLOSED);
    assert(m1.count == 1);

    close(b[1]);
    worker_msg_t m2;
    read_msg(sv[0], &m2);
    assert(m2.type == WORKER_MSG_CONNECTIONS_CLOSED);
    assert(m2.count == 1);

    close(sv[0]);
    reap_ok(pid);
}

int main(void) {
    test_eof_shuts_worker_down();
    test_data_then_eof_shuts_worker_down();
    test_stop_releases_fds_and_is_idempotent();
    test_receive_fd_and_notify_on_close();
    test_client_data_discarded_then_notify();
    test_two_clients_notify_per_close();
    printf("test_worker: all passed\n");
    return 0;
}
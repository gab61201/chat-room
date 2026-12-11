#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include <assert.h>
#include <stdio.h>
#include <sys/socket.h>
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

int main(void) {
    test_eof_shuts_worker_down();
    test_data_then_eof_shuts_worker_down();
    test_stop_releases_fds_and_is_idempotent();
    printf("test_worker: all passed\n");
    return 0;
}
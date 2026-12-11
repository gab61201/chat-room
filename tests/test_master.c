#define _POSIX_C_SOURCE 200809L

#include "master.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_PORT 18888

/* --- helpers --- */

/* Attempts a TCP connect to 127.0.0.1:port. Returns 0 on success. */
static int try_connect(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
    return rc;
}

static Master *g_run_master;

static void *run_master_thread(void *arg) {
    (void)arg;
    return (void *)(intptr_t)master_run(g_run_master);
}

/* --- slice 1: listen socket is up --- */

static void test_start_allows_connect(void) {
    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, &m) == 0);
    assert(try_connect(TEST_PORT) == 0);
    master_stop(&m);
}

/* --- slice 2: accepted connections are closed by the server --- */

static void test_connection_is_accepted_and_closed(void) {
    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, &m) == 0);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(TEST_PORT);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    /* Run master_run on a helper thread, then verify the server accepted
     * and closed its end (read returns EOF, not a timeout). */
    g_run_master = &m;
    pthread_t runner;
    assert(pthread_create(&runner, NULL, run_master_thread, NULL) == 0);

    struct timeval tv = {1, 0}; /* fail fast if the server never accepts */
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    char buf[1];
    ssize_t n = read(fd, buf, sizeof(buf));

    kill(getpid(), SIGTERM);
    void *ret = NULL;
    assert(pthread_join(runner, &ret) == 0);
    assert((ssize_t)(intptr_t)ret == 0); /* graceful shutdown */
    assert(n == 0); /* EOF: server accepted and closed the connection */

    close(fd);
    master_stop(&m);
}

/* --- slice 3: SIGINT also shuts down gracefully and closes all fds --- */

static void test_sigint_shuts_down_and_releases_fds(void) {
    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, &m) == 0);
    assert(m.listen_fd >= 0 && m.signal_fd >= 0 && m.epfd >= 0);

    g_run_master = &m;
    pthread_t runner;
    assert(pthread_create(&runner, NULL, run_master_thread, NULL) == 0);

    /* Let the loop enter epoll_wait, then send SIGINT. */
    struct timespec ts = {0, 50 * 1000 * 1000}; /* 50 ms */
    nanosleep(&ts, NULL);
    kill(getpid(), SIGINT);
    void *ret = NULL;
    assert(pthread_join(runner, &ret) == 0);
    assert((ssize_t)(intptr_t)ret == 0);

    /* master_run must not close fds itself; master_stop owns cleanup. */
    assert(m.epfd >= 0);
    master_stop(&m);
    assert(m.listen_fd == -1 && m.signal_fd == -1 && m.epfd == -1);
    /* Idempotent. */
    master_stop(&m);
}

/* --- slice 4: master_start creates the shm region; master_stop releases it --- */

static void test_shm_region_lifecycle(void) {
    /* Remove stale state left by a previously crashed run. */
    shm_destroy(MASTER_SHM_NAME);

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, &m) == 0);

    /* The region must exist and be zero-initialized: an independent
     * mapping (what a Worker would do) attaches and sees clean state. */
    shm_global_t *ext = NULL;
    assert(shm_attach(MASTER_SHM_NAME, &ext) == SHM_OK);
    assert(ext->online_users == 0);
    assert(ext->total_rooms == 0);
    assert(ext->total_requests == 0);
    assert(ext->account_cap == MASTER_SHM_ACCOUNT_CAP);
    shm_detach(ext);

    /* Master holds its own mapping while running. */
    assert(m.shm != NULL);

    master_stop(&m);

    /* Shutdown must unlink the name so a fresh server can start. */
    shm_global_t *after = NULL;
    assert(shm_attach(MASTER_SHM_NAME, &after) != SHM_OK);
}

/* --- slice 5: master_start forks n_workers children; master_stop reaps them --- */

static void test_fork_workers_and_reap_on_stop(void) {
    shm_destroy(MASTER_SHM_NAME); /* stale state from a crashed run */

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 2, &m) == 0);
    assert(m.n_workers == 2);
    assert(m.worker_pids != NULL && m.worker_udss != NULL);

    pid_t pids[2];
    for (int i = 0; i < 2; i++) {
        pids[i] = m.worker_pids[i];
        assert(pids[i] > 0);
        int status = 0;
        /* Children are alive, blocked in their epoll loops. */
        assert(waitpid(pids[i], &status, WNOHANG) == 0);
    }

    master_stop(&m);

    for (int i = 0; i < 2; i++) {
        int status = 0;
        assert(waitpid(pids[i], &status, WNOHANG) == -1);
        assert(errno == ECHILD); /* reaped by master_stop */
    }
    assert(m.n_workers == 0);
    assert(m.worker_pids == NULL && m.worker_udss == NULL);
}

/* --- slice 6: n_workers <= 0 means sysconf(_SC_NPROCESSORS_ONLN) --- */

static void test_zero_workers_means_sysconf_count(void) {
    shm_destroy(MASTER_SHM_NAME);

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 0, &m) == 0);
    long auto_n = sysconf(_SC_NPROCESSORS_ONLN);
    assert(auto_n > 0);
    assert(m.n_workers == (int)auto_n);
    master_stop(&m);
}

/* --- slice 7: a killed worker does not hang master_stop --- */

static void test_stop_reaps_dead_worker(void) {
    shm_destroy(MASTER_SHM_NAME);

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 2, &m) == 0);
    assert(m.n_workers == 2 && m.worker_pids != NULL);
    pid_t pids[2] = {m.worker_pids[0], m.worker_pids[1]};

    assert(kill(pids[0], SIGKILL) == 0);
    master_stop(&m); /* must reap the zombie and the EOF-exited survivor */

    for (int i = 0; i < 2; i++) {
        int status = 0;
        assert(waitpid(pids[i], &status, WNOHANG) == -1);
        assert(errno == ECHILD);
    }
}

int main(void) {
    /* Clear stale shm left by a previously crashed run (master_start
     * refuses to start while the name exists, by design). */
    shm_destroy(MASTER_SHM_NAME);

    test_start_allows_connect();
    test_connection_is_accepted_and_closed();
    test_sigint_shuts_down_and_releases_fds();
    test_shm_region_lifecycle();
    test_fork_workers_and_reap_on_stop();
    test_zero_workers_means_sysconf_count();
    test_stop_reaps_dead_worker();
    printf("test_master: all passed\n");
    return 0;
}
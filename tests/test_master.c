#define _POSIX_C_SOURCE 200809L

#include "master.h"
#include "db.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 18888

/* --- helpers --- */

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000 * 1000};
    nanosleep(&ts, NULL);
}

/* Polls m->assigned[idx] until it equals val (up to ~2 s), then asserts.
 * assigned[] is written by the master_run thread; polling tolerates the
 * event-②/③ notification latency. */
static void wait_assigned(Master *m, int idx, uint32_t val) {
    for (int t = 0; t < 400; t++) {
        if (m->assigned[idx] == val) return;
        nap_ms(5);
    }
    assert(m->assigned[idx] == val);
}

/* Attempts a TCP connect to 127.0.0.1:port. Returns the fd, or -1. */
static int tcp_connect(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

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
    assert(master_start("127.0.0.1", TEST_PORT, 1, 100, &m) == 0);
    assert(try_connect(TEST_PORT) == 0);
    master_stop(&m);
}

/* --- slice 2: accepted connections are dispatched to workers --- */

static void test_connection_is_accepted_and_closed(void) {
    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, 100, &m) == 0);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(TEST_PORT);
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    /* Run master_run on a helper thread, then verify the server accepted
     * the connection and dispatched it to its worker: the client's end
     * must stay open (the Worker owns the fd now, not a Master close). */
    g_run_master = &m;
    pthread_t runner;
    assert(pthread_create(&runner, NULL, run_master_thread, NULL) == 0);

    wait_assigned(&m, 0, 1); /* dispatched to worker 0 */

    kill(getpid(), SIGTERM);
    void *ret = NULL;
    assert(pthread_join(runner, &ret) == 0);
    assert((ssize_t)(intptr_t)ret == 0); /* graceful shutdown */

    close(fd);
    master_stop(&m);
}

/* --- slice 3: SIGINT also shuts down gracefully and closes all fds --- */

static void test_sigint_shuts_down_and_releases_fds(void) {
    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, 100, &m) == 0);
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
    assert(master_start("127.0.0.1", TEST_PORT, 1, 100, &m) == 0);

    /* The region must exist and be zero-initialized: an independent
     * mapping (what a Worker would do) attaches and sees clean state. */
    shm_global_t *ext = NULL;
    assert(shm_attach(MASTER_SHM_NAME, &ext) == SHM_OK);
    assert(ext->online_users == 0);
    assert(ext->total_rooms == 0);
    assert(ext->total_requests == 0);
    assert(ext->account_cap == MASTER_SHM_ACCOUNT_CAP);
    assert(ext->account_cap == 65536U);
    assert(shm_is_blocked(ext, 1024U) == 0);
    assert(shm_is_blocked(ext, 65535U) == 0);
    assert(shm_is_blocked(ext, 65536U) == SHM_ERR_RANGE);
    shm_detach(ext);

    /* Master holds its own mapping while running. */
    assert(m.shm != NULL);

    master_stop(&m);

    /* Shutdown must unlink the name so a fresh server can start. */
    shm_global_t *after = NULL;
    assert(shm_attach(MASTER_SHM_NAME, &after) != SHM_OK);
}

/* --- startup seeding: total_rooms comes from the DB (docs/server.md 2.1) --- */

static void rm_chat_db(void) {
    unlink(MASTER_DB_PATH);
    unlink(MASTER_DB_PATH "-wal");
    unlink(MASTER_DB_PATH "-shm");
}

static void test_total_rooms_seeded_from_db(void) {
    shm_destroy(MASTER_SHM_NAME);
    rm_chat_db();

    /* a previous server run left two rooms behind */
    Db *db = NULL;
    uint32_t id = 0;
    assert(db_open(MASTER_DB_PATH, &db) == DB_OK);
    assert(db_init_schema(db) == DB_OK);
    assert(db_create_room(db, "lobby", 0, NULL, &id) == DB_OK);
    assert(db_create_room(db, "vip", 1, "pw", &id) == DB_OK);
    db_close(db);

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 1, 100, &m) == 0);
    assert(m.shm->total_rooms == 2);

    /* a Worker-side mapping sees the seeded value too */
    shm_global_t *ext = NULL;
    assert(shm_attach(MASTER_SHM_NAME, &ext) == SHM_OK);
    assert(ext->total_rooms == 2);
    shm_detach(ext);

    master_stop(&m);
    rm_chat_db();
}

/* --- broadcast relay (docs/broadcast.md) --- */

static void test_relay_broadcast(void) {
    /* A hand-built Master: only n_workers / worker_alive / worker_bcast are
     * read by the relay. rx[i] stands in for Worker i's end of its channel. */
    int mfd[3], rx[3];
    for (int i = 0; i < 3; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
        mfd[i] = sv[0];
        rx[i] = sv[1];
    }
    unsigned char alive[3] = {1, 0, 1}; /* worker 1 is dead */
    Master m;
    memset(&m, 0, sizeof(m));
    m.n_workers = 3;
    m.worker_alive = alive;
    m.worker_bcast = mfd;

    const uint8_t dg[] = "datagram-0123456789";
    /* from worker 0: only worker 2 gets it (1 is dead, 0 is the source) */
    assert(master_relay_broadcast(&m, 0, dg, sizeof(dg)) == 1);
    uint8_t got[64];
    assert(recv(rx[2], got, sizeof(got), MSG_DONTWAIT) == (ssize_t)sizeof(dg));
    assert(memcmp(got, dg, sizeof(dg)) == 0);
    assert(recv(rx[0], got, sizeof(got), MSG_DONTWAIT) < 0);
    assert(recv(rx[1], got, sizeof(got), MSG_DONTWAIT) < 0);

    /* from worker 2: only worker 0 */
    assert(master_relay_broadcast(&m, 2, dg, sizeof(dg)) == 1);
    assert(recv(rx[0], got, sizeof(got), MSG_DONTWAIT) == (ssize_t)sizeof(dg));
    assert(recv(rx[2], got, sizeof(got), MSG_DONTWAIT) < 0);

    /* a clogged Worker drops the datagram; the Master does not block */
    static uint8_t junk[4096];
    ssize_t rc = 0;
    for (int i = 0; i < 100000 && rc >= 0; i++) {
        rc = send(mfd[2], junk, sizeof(junk), MSG_DONTWAIT);
    }
    assert(rc < 0);
    assert(master_relay_broadcast(&m, 0, dg, sizeof(dg)) == 0);

    for (int i = 0; i < 3; i++) {
        close(mfd[i]);
        close(rx[i]);
    }
}

/* --- Writer process: forked at start, reaped at stop (docs/writer.md 8) --- */

static void test_writer_forked_and_reaped(void) {
    shm_destroy(MASTER_SHM_NAME);
    rm_chat_db();

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 2, 100, &m) == 0);
    assert(m.writer_pid > 0);
    assert(m.writer_fd == -1); /* Master gave up its send end after forking */

    pid_t wpid = m.writer_pid;
    assert(kill(wpid, 0) == 0); /* alive, blocked waiting for messages */
    int status = 0;
    assert(waitpid(wpid, &status, WNOHANG) == 0);

    master_stop(&m);

    /* reaped: the pid no longer exists as our child, exit was clean */
    assert(m.writer_pid == -1);
    assert(kill(wpid, 0) != 0 && errno == ESRCH);
    rm_chat_db();
}

/* --- slice 5: master_start forks n_workers children; master_stop reaps them --- */

static void test_fork_workers_and_reap_on_stop(void) {
    shm_destroy(MASTER_SHM_NAME); /* stale state from a crashed run */

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 2, 100, &m) == 0);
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
    assert(master_start("127.0.0.1", TEST_PORT, 0, 100, &m) == 0);
    long auto_n = sysconf(_SC_NPROCESSORS_ONLN);
    assert(auto_n > 0);
    assert(m.n_workers == (int)auto_n);
    master_stop(&m);
}

/* --- slice 7: a killed worker does not hang master_stop --- */

static void test_stop_reaps_dead_worker(void) {
    shm_destroy(MASTER_SHM_NAME);

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 2, 100, &m) == 0);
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

/* --- slice 8: master_pick_worker follows least-assigned + rr_next tie-break (§2.6) --- */

static void test_pick_worker_rules(void) {
    Master m;
    memset(&m, 0, sizeof(m));
    uint32_t assigned[3];
    unsigned char alive[3] = {1, 1, 1};
    m.n_workers = 3;
    m.assigned = assigned;
    m.worker_alive = alive;
    m.per_worker_cap = 10;

    /* Cold start (all zero): dispatch sequence is pure round-robin 0,1,2,0,
     * emulating the dispatcher's assigned++ / rr_next update. */
    m.rr_next = 0;
    assigned[0] = assigned[1] = assigned[2] = 0;
    int order[4];
    for (int k = 0; k < 4; k++) {
        int b = master_pick_worker(&m);
        assert(b >= 0);
        order[k] = b;
        m.assigned[b]++;
        m.rr_next = (b + 1) % 3;
    }
    assert(order[0] == 0 && order[1] == 1 && order[2] == 2 && order[3] == 0);

    /* Least-assigned wins regardless of where rr_next points. */
    assigned[0] = 0; assigned[1] = 2; assigned[2] = 1;
    m.rr_next = 1;
    assert(master_pick_worker(&m) == 0);

    /* Tie: forward scan from rr_next, first met wins. */
    assigned[0] = 1; assigned[1] = 1; assigned[2] = 2;
    m.rr_next = 1; /* scan 1,2,0 -> worker 1 */
    assert(master_pick_worker(&m) == 1);
    m.rr_next = 0; /* scan 0,1,2 -> worker 0 */
    assert(master_pick_worker(&m) == 0);
    m.rr_next = 2; /* scan 2,0,1 -> counts [1,1,2]: worker 0 */
    assert(master_pick_worker(&m) == 0);

    /* Dead workers are never picked, even with a zero count. */
    alive[1] = 0;
    assigned[0] = 1; assigned[1] = 0; assigned[2] = 0;
    m.rr_next = 0; /* alive: 0(count 1), 2(count 0) -> worker 2 */
    assert(master_pick_worker(&m) == 2);

    /* Every alive worker at cap -> -1 (stop dispatching, §2.5). */
    alive[1] = 1;
    m.per_worker_cap = 1;
    assigned[0] = 1; assigned[1] = 1; assigned[2] = 1;
    assert(master_pick_worker(&m) == -1);

    /* No alive workers at all -> -1. */
    alive[0] = alive[1] = alive[2] = 0;
    assert(master_pick_worker(&m) == -1);
}

/* --- slice 9: end-to-end dispatch + per-worker cap pause/resume ---
 *
 * Determinism note: every decrement assertion runs with NO connection
 * waiting in the backlog, so the quota cannot be re-incremented by a
 * resume dispatch before the poll observes it. */

static void test_dispatch_cap_and_close_notify(void) {
    shm_destroy(MASTER_SHM_NAME);

    Master m;
    /* 1 worker, cap = 1: only one connection may ever be assigned. */
    assert(master_start("127.0.0.1", TEST_PORT, 1, 1, &m) == 0);
    assert(m.per_worker_cap == 1);

    g_run_master = &m;
    pthread_t runner;
    assert(pthread_create(&runner, NULL, run_master_thread, NULL) == 0);

    /* 1. c1 is dispatched: quota goes 0 -> 1. */
    int c1 = tcp_connect(TEST_PORT);
    assert(c1 >= 0);
    wait_assigned(&m, 0, 1);

    /* 2. c1 closes with nothing pending: event ② takes the quota to 0. */
    close(c1);
    wait_assigned(&m, 0, 0);

    /* 3. A fresh connection dispatches again. */
    int c2 = tcp_connect(TEST_PORT);
    assert(c2 >= 0);
    wait_assigned(&m, 0, 1);

    /* 4. c2 holds the only slot: c3 stays in the backlog, quota frozen
     *    at 1 (the Master stopped accepting, §2.5). */
    int c3 = tcp_connect(TEST_PORT);
    assert(c3 >= 0);
    nap_ms(200);
    assert(m.assigned[0] == 1);

    /* 5. c2 closes: event ② frees the slot and the Master resumes
     *    accepting — the backlog's c3 is then dispatched (0 -> 1). */
    close(c2);
    for (int t = 0; t < 400 && m.listen_paused; t++) nap_ms(5);
    assert(!m.listen_paused);
    wait_assigned(&m, 0, 1);

    kill(getpid(), SIGTERM);
    void *ret = NULL;
    assert(pthread_join(runner, &ret) == 0);
    assert((ssize_t)(intptr_t)ret == 0);
    close(c3);
    master_stop(&m);
}

/* --- slice 10: worker death resets its quota (event ③) --- */

static void test_worker_death_resets_quota(void) {
    shm_destroy(MASTER_SHM_NAME);

    Master m;
    assert(master_start("127.0.0.1", TEST_PORT, 2, 100, &m) == 0);
    assert(m.n_workers == 2);
    pid_t dead = m.worker_pids[0];

    g_run_master = &m;
    pthread_t runner;
    assert(pthread_create(&runner, NULL, run_master_thread, NULL) == 0);

    /* Cold-start RR: c1 -> worker 0, c2 -> worker 1, c3 -> worker 0. */
    int c1 = tcp_connect(TEST_PORT);
    int c2 = tcp_connect(TEST_PORT);
    int c3 = tcp_connect(TEST_PORT);
    assert(c1 >= 0 && c2 >= 0 && c3 >= 0);
    wait_assigned(&m, 0, 2);
    wait_assigned(&m, 1, 1);

    /* SIGKILL worker 0: the Master sees EOF on its UDS and resets the
     * counter to 0 — a fact, not an estimate (§2.4 event ③). */
    assert(kill(dead, SIGKILL) == 0);
    wait_assigned(&m, 0, 0);

    /* Only the survivor takes new connections. */
    int c4 = tcp_connect(TEST_PORT);
    assert(c4 >= 0);
    wait_assigned(&m, 1, 2);
    nap_ms(100);
    assert(m.assigned[0] == 0); /* dead worker never regains assignments */

    kill(getpid(), SIGTERM);
    void *ret = NULL;
    assert(pthread_join(runner, &ret) == 0);
    assert((ssize_t)(intptr_t)ret == 0);
    close(c1); close(c2); close(c3); close(c4);
    master_stop(&m);
}

int main(void) {
    /* Clear stale shm left by a previously crashed run (master_start
     * refuses to start while the name exists, by design). */
    shm_destroy(MASTER_SHM_NAME);
    rm_chat_db(); /* rooms from an earlier run would skew total_rooms */

    test_start_allows_connect();
    test_connection_is_accepted_and_closed();
    test_sigint_shuts_down_and_releases_fds();
    test_shm_region_lifecycle();
    test_total_rooms_seeded_from_db();
    test_writer_forked_and_reaped();
    test_relay_broadcast();
    test_fork_workers_and_reap_on_stop();
    test_zero_workers_means_sysconf_count();
    test_stop_reaps_dead_worker();
    test_pick_worker_rules();
    test_dispatch_cap_and_close_notify();
    test_worker_death_resets_quota();
    printf("test_master: all passed\n");
    return 0;
}
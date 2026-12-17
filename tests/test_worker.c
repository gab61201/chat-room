#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include "ipc.h"
#include "net.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define E2E_SHM  "/chat_worker_e2e_test"
#define E2E_DB   "./build/test_worker_e2e.db"
#define CHILD_DB "./build/test_worker_child.db"

/* --- shared harness: real shm + real DB --- */

static shm_global_t *g_shm;
static Db *g_db;

static void harness_setup(void) {
    shm_destroy(E2E_SHM);
    unlink(E2E_DB);
    unlink(E2E_DB "-wal");
    unlink(E2E_DB "-shm");
    unlink(CHILD_DB);
    unlink(CHILD_DB "-wal");
    unlink(CHILD_DB "-shm");

    assert(shm_create(E2E_SHM, 64, &g_shm) == SHM_OK);
    assert(db_open(E2E_DB, &g_db) == DB_OK);
    assert(db_init_schema(g_db) == DB_OK);
}

static void harness_teardown(void) {
    db_close(g_db);
    shm_detach(g_shm);
    shm_destroy(E2E_SHM);
    unlink(E2E_DB);
    unlink(E2E_DB "-wal");
    unlink(E2E_DB "-shm");
    unlink(CHILD_DB);
    unlink(CHILD_DB "-wal");
    unlink(CHILD_DB "-shm");
}

/* --- helpers --- */

/* Forks a child that owns own_fd (closes other_fd), runs the worker loop
 * with a real DispatchCtx and exits with the worker status: 0 = graceful,
 * 2 = start failed, 3 = run failed. Returns the child pid. */
static pid_t fork_worker(int own_fd, int other_fd) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(other_fd); /* not ours */
        Db *cdb = NULL;
        if (db_open(CHILD_DB, &cdb) != DB_OK) {
            _exit(2);
        }
        db_init_schema(cdb);
        Worker w;
        DispatchCtx ctx;
        ctx.client_fd = -1;
    ctx.writer_fd = -1;
    ctx.bcast_fd = -1;
        ctx.db = cdb;
        ctx.shm = g_shm;      /* inherited mapping of the same region */
        ctx.sessions = &w.sessions; /* worker_start fills this table in */
        if (worker_start(own_fd, &ctx, &w) != 0) {
            _exit(2);
        }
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

/* --- client-side packet helpers --- */

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t rd_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

/* Build "len (u16 BE) + bytes" string field. Returns bytes written. */
static uint32_t put_str(uint8_t *buf, const char *s) {
    size_t len = strlen(s);
    buf[0] = (uint8_t)(len >> 8);
    buf[1] = (uint8_t)(len & 0xFF);
    memcpy(buf + 2, s, len);
    return (uint32_t)len + 2;
}

static void send_pkt(int fd, uint16_t opcode, uint16_t seq,
                     const uint8_t *payload, uint32_t len) {
    uint8_t buf[PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD];
    int n = proto_encode(buf, sizeof(buf), opcode, seq, payload, len);
    assert(n > 0);
    assert(net_send_all(fd, buf, (size_t)n) == 0);
}

/* Read packets until a non-PING packet arrives, answering each PING
 * with PONG (a well-behaved client). A new connection is probed
 * immediately (docs/heartbeat.md §2), so responses may follow an
 * unsolicited PING. Fails on EOF. Returns the packet payload length. */
static int recv_response(int fd, PacketHeader *hdr, uint8_t *payload,
                         size_t cap) {
    for (;;) {
        int n = net_recv_packet(fd, hdr, payload, cap);
        assert(n >= 0);
        if (hdr->opcode != OP_PING) {
            return n;
        }
        send_pkt(fd, OP_PONG, 0, NULL, 0);
    }
}

/* Like recv_response, but never answers a PING. For connections the Worker
 * is about to hang up (garbage input): a PONG sent after the Worker has
 * closed would hit a dead socket (EPIPE) or trigger an RST that turns the
 * final EOF read into ECONNRESET. */
static int recv_response_quiet(int fd, PacketHeader *hdr, uint8_t *payload,
                               size_t cap) {
    for (;;) {
        int n = net_recv_packet(fd, hdr, payload, cap);
        assert(n >= 0);
        if (hdr->opcode != OP_PING) {
            return n;
        }
    }
}

/* --- in-process worker (pthread) for business-path tests --- */

typedef struct {
    int master_uds; /* our end of the socketpair: master simulator */
    Worker w;
    pthread_t tid;
} InProc;

static void *runner_fn(void *arg) {
    Worker *w = (Worker *)arg;
    worker_run(w);
    return NULL;
}

static void inproc_start(InProc *p) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    p->master_uds = sv[0];

    DispatchCtx ctx;
    ctx.client_fd = -1;
    ctx.writer_fd = -1;
    ctx.bcast_fd = -1;
    ctx.db = g_db;
    ctx.shm = g_shm;
    ctx.sessions = &p->w.sessions; /* must match the worker's own table */
    assert(worker_start(sv[1], &ctx, &p->w) == 0);

    assert(pthread_create(&p->tid, NULL, runner_fn, &p->w) == 0);
}

/* Closing the master end makes the worker see UDS EOF and exit; then
 * joins the thread and releases fds. */
static void inproc_stop(InProc *p) {
    close(p->master_uds);
    assert(pthread_join(p->tid, NULL) == 0);
    worker_stop(&p->w);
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
    DispatchCtx ctx;
    ctx.client_fd = -1;
    ctx.writer_fd = -1;
    ctx.bcast_fd = -1;
    ctx.db = g_db;
    ctx.shm = g_shm;
    ctx.sessions = &w.sessions;
    assert(worker_start(sv[1], &ctx, &w) == 0);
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

/* --- slice 5: a full garbage header gets PROTO_ERR, then close notice --- */

static void test_garbage_header_proto_err_then_notify(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork_worker(sv[1], sv[0]);
    close(sv[1]);

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(sv[0], client[0]);
    close(client[0]);

    /* 14 bytes with a wrong magic: a complete but invalid header */
    uint8_t garbage[PROTO_HEADER_SIZE];
    memset(garbage, 0xAB, sizeof(garbage));
    assert(write(client[1], garbage, sizeof(garbage)) ==
           (ssize_t)sizeof(garbage));

    /* Best-effort PROTO_ERR response, seq = 0 (header untrustworthy).
     * Skip the immediate first probe if it races ahead. */
    PacketHeader hdr;
    uint8_t resp[256];
    int n = recv_response_quiet(client[1], &hdr, resp, sizeof(resp));
    assert(n > 0 || hdr.opcode == OP_ERROR_RESP);
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(hdr.seq == 0);
    assert(rd_u16(resp) == 1); /* PROTO_ERR */

    /* Then the worker hangs up: EOF on the client side */
    assert(read(client[1], resp, 1) == 0);

    /* And the close is reported to the Master */
    worker_msg_t msg;
    read_msg(sv[0], &msg);
    assert(msg.type == WORKER_MSG_CONNECTIONS_CLOSED);
    assert(msg.count == 1);

    close(client[1]);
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

/* --- slice 7: registration end-to-end through the worker loop --- */

static void test_register_e2e(void) {
    InProc p;
    inproc_start(&p);

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(p.master_uds, client[0]);
    close(client[0]);

    uint8_t payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "alice");
    n += put_str(payload + n, "secret1");
    n += put_str(payload + n, "Alice");
    send_pkt(client[1], OP_REGISTER_REQ, 1, payload, n);

    PacketHeader hdr;
    uint8_t resp[256];
    int got = recv_response(client[1], &hdr, resp, sizeof(resp));
    assert(got > 0);
    assert(hdr.opcode == OP_REGISTER_RESP);
    assert(hdr.seq == 1);
    assert(rd_u16(resp) == 0);     /* OK */
    assert(rd_u32(resp + 2) == 1); /* user_id */

    /* cleanup: disconnect, expect the close notice, stop the worker */
    close(client[1]);
    worker_msg_t msg;
    read_msg(p.master_uds, &msg);
    assert(msg.count == 1);
    inproc_stop(&p);
}

/* --- slice 8: login end-to-end, then authorized-but-unimplemented op --- */

static void test_login_e2e_then_auth_routing(void) {
    InProc p;
    inproc_start(&p);

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(p.master_uds, client[0]);
    close(client[0]);

    PacketHeader hdr;
    uint8_t resp[256];

    /* register */
    uint8_t payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "carol");
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, "Carol");
    send_pkt(client[1], OP_REGISTER_REQ, 1, payload, n);
    assert(recv_response(client[1], &hdr, resp, sizeof(resp)) > 0);
    assert(rd_u16(resp) == 0);

    /* login */
    n = 0;
    n += put_str(payload + n, "carol");
    n += put_str(payload + n, "pw-123");
    send_pkt(client[1], OP_LOGIN_REQ, 2, payload, n);
    assert(recv_response(client[1], &hdr, resp, sizeof(resp)) > 0);
    assert(hdr.opcode == OP_LOGIN_RESP);
    assert(rd_u16(resp) == 0);
    assert(rd_u32(resp + 2) == 1);
    uint16_t ulen = rd_u16(resp + 6);
    assert(ulen == 5 && memcmp(resp + 8, "Carol", 5) == 0);

    /* logged in but unimplemented op: INTERNAL_ERROR, connection kept */
    send_pkt(client[1], OP_MSG_PUSH, 3, NULL, 0); /* server-only opcode */
    assert(recv_response(client[1], &hdr, resp, sizeof(resp)) > 0);
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(hdr.seq == 3);
    assert(rd_u16(resp) == 5); /* INTERNAL_ERROR */

    close(client[1]);
    worker_msg_t msg;
    read_msg(p.master_uds, &msg);
    inproc_stop(&p);
}

/* --- slice 9: garbage -> PROTO_ERR then hangup, in-process variant --- */

static void test_garbage_e2e(void) {
    InProc p;
    inproc_start(&p);

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(p.master_uds, client[0]);
    close(client[0]);

    uint8_t garbage[PROTO_HEADER_SIZE];
    memset(garbage, 0xCD, sizeof(garbage));
    assert(write(client[1], garbage, sizeof(garbage)) ==
           (ssize_t)sizeof(garbage));

    PacketHeader hdr;
    uint8_t resp[256];
    int got = recv_response_quiet(client[1], &hdr, resp, sizeof(resp));
    assert(got > 0);
    assert(hdr.opcode == OP_ERROR_RESP);
    assert(rd_u16(resp) == 1); /* PROTO_ERR */

    /* hangup: EOF */
    assert(read(client[1], resp, 1) == 0);

    worker_msg_t msg;
    read_msg(p.master_uds, &msg);
    assert(msg.count == 1);

    close(client[1]);
    inproc_stop(&p);
}

/* --- slice 11: silent client gets PINGed, then recycled --- */

static void test_silent_client_recycled(void) {
    InProc p;
    inproc_start(&p);
    p.w.ping_interval_ms = 60; /* ms-scale test */
    p.w.pong_miss_limit = 2;

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(p.master_uds, client[0]);
    close(client[0]);

    /* limit+1 = 3 PINGs (seq=0, empty payload), then EOF */
    PacketHeader hdr;
    uint8_t buf[64];
    for (int i = 0; i < 3; i++) {
        int n = net_recv_packet(client[1], &hdr, buf, sizeof(buf));
        assert(n >= 0);
        assert(hdr.opcode == OP_PING);
        assert(hdr.seq == 0);
        assert(n == 0); /* empty payload */
    }
    /* next scan sees pending_ping > limit: hang up */
    assert(read(client[1], buf, 1) == 0);

    worker_msg_t msg;
    read_msg(p.master_uds, &msg);
    assert(msg.count == 1);

    close(client[1]);
    inproc_stop(&p);
}

/* --- slice 12: a PONG-answering client survives past several intervals --- */

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

static void test_pong_keeps_connection(void) {
    InProc p;
    inproc_start(&p);
    p.w.ping_interval_ms = 60;

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(p.master_uds, client[0]);
    close(client[0]);

    /* Answer every PING with PONG for 4 intervals; the connection must
     * survive. Then disconnect voluntarily: exactly one close notice. */
    uint64_t deadline = mono_ms() + 240; /* 4 × 60 ms */
    int pings = 0;
    while (mono_ms() < deadline) {
        PacketHeader hdr;
        uint8_t buf[64];
        int n = net_recv_packet(client[1], &hdr, buf, sizeof(buf));
        assert(n >= 0); /* EOF would mean we were recycled: fail */
        if (hdr.opcode == OP_PING) {
            pings++;
            send_pkt(client[1], OP_PONG, 0, NULL, 0);
        }
    }
    assert(pings >= 2); /* at least a couple of probes happened */

    close(client[1]);
    worker_msg_t msg;
    read_msg(p.master_uds, &msg);
    assert(msg.count == 1);

    inproc_stop(&p);
}

/* --- slice 13: online_users balance across login and disconnect --- */

static void test_online_users_balance(void) {
    InProc p;
    inproc_start(&p);

    int client[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client) == 0);
    send_fd(p.master_uds, client[0]);
    close(client[0]);

    PacketHeader hdr;
    uint8_t resp[256];

    uint8_t payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "carol");
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, "Carol");
    send_pkt(client[1], OP_REGISTER_REQ, 1, payload, n);
    assert(recv_response(client[1], &hdr, resp, sizeof(resp)) > 0);
    assert(rd_u16(resp) == 0);

    n = 0;
    n += put_str(payload + n, "carol");
    n += put_str(payload + n, "pw-123");
    send_pkt(client[1], OP_LOGIN_REQ, 2, payload, n);
    assert(recv_response(client[1], &hdr, resp, sizeof(resp)) > 0);
    assert(rd_u16(resp) == 0);
    assert(g_shm->online_users == 1);

    /* Disconnect: the logged-in session must decrement the counter
     * before the close notice reaches the Master. */
    close(client[1]);
    worker_msg_t msg;
    read_msg(p.master_uds, &msg);
    assert(msg.count == 1);
    assert(g_shm->online_users == 0);

    inproc_stop(&p);
}

/* --- slice 10: sessions table mismatch is rejected at start --- */

static void test_sessions_mismatch_rejected(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    Worker other;
    DispatchCtx ctx;
    ctx.client_fd = -1;
    ctx.writer_fd = -1;
    ctx.bcast_fd = -1;
    ctx.db = g_db;
    ctx.shm = g_shm;
    ctx.sessions = &other.sessions; /* a different table than the Worker's */

    Worker w;
    assert(worker_start(sv[1], &ctx, &w) != 0);
    /* worker_start must not leak on failure: epfd/uds released */

    close(sv[0]);
    close(sv[1]);
}

int main(void) {
    harness_setup();

    test_eof_shuts_worker_down();
    test_data_then_eof_shuts_worker_down();
    test_stop_releases_fds_and_is_idempotent();
    test_receive_fd_and_notify_on_close();
    test_garbage_header_proto_err_then_notify();
    test_two_clients_notify_per_close();

    /* Business-path tests need a pristine DB and shm: user ids and
     * counters must not leak between slices. */
    harness_teardown();
    harness_setup();
    test_register_e2e();

    harness_teardown();
    harness_setup();
    test_login_e2e_then_auth_routing();

    harness_teardown();
    harness_setup();
    test_garbage_e2e();

    harness_teardown();
    harness_setup();
    test_silent_client_recycled();

    harness_teardown();
    harness_setup();
    test_pong_keeps_connection();

    harness_teardown();
    harness_setup();
    test_online_users_balance();

    harness_teardown();
    harness_setup();
    test_sessions_mismatch_rejected();

    harness_teardown();
    printf("test_worker: all passed\n");
    return 0;
}
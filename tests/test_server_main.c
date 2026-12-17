#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

/* Black-box integration test for chat-server (docs/server_main.md §4):
 * fork + execv the real binary, speak the real wire protocol over TCP,
 * then signal it. No master/worker objects are linked into this test, so
 * master_run's signalfd behaviour never pollutes the test process. The db
 * module is linked only to read back what the server persisted. */

#include "net.h"
#include "db.h"
#include "sqlite3.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h> /* O_RDWR for the shm check */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h> /* shm_open: glibc >= 2.44 declares it here, not fcntl.h */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_BIN "./build/chat-server"
#define TEST_PORT  18891

/* --- helpers --- */

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000 * 1000};
    nanosleep(&ts, NULL);
}

static void rm_db(void) {
    unlink("./build/chat.db");
    unlink("./build/chat.db-wal");
    unlink("./build/chat.db-shm");
}

/* master_start refuses to run while the shm name exists (by design);
 * a previously crashed test run could leave it behind. Clear it first. */
static void clear_shm(void) {
    shm_unlink("/chat_shm"); /* ignore errors: may not exist */
}

static void shm_gone(void) {
    /* MASTER_SHM_NAME from master.h, duplicated here to keep the test
     * black-box (no server headers linked). */
    int fd = shm_open("/chat_shm", O_RDWR, 0);
    if (fd >= 0) {
        close(fd);
    }
    assert(fd < 0); /* shm_unlink must have happened */
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

/* Build "len (u16 BE) + bytes" string field. Returns bytes written. */
static uint32_t put_str(uint8_t *buf, const char *s) {
    size_t len = strlen(s);
    buf[0] = (uint8_t)(len >> 8);
    buf[1] = (uint8_t)(len & 0xFF);
    memcpy(buf + 2, s, len);
    return (uint32_t)len + 2;
}

/* Leak guard: if an assert kills the test mid-flight, the spawned
 * server would keep the port and shm alive and poison the next run. */
static pid_t g_child = -1;

static void cleanup_child(void) {
    if (g_child > 0) {
        kill(g_child, SIGKILL);
        int status;
        waitpid(g_child, &status, 0);
        g_child = -1;
    }
    shm_unlink("/chat_shm");
    rm_db();
}

/* Fork + exec chat-server with the given args. Returns the child pid. */
static pid_t spawn_server(char *const argv[]) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        /* An assert() abort skips atexit(): make sure the server cannot
         * outlive the test and keep its port, shm and stdout pipe. */
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        execv(SERVER_BIN, argv);
        fprintf(stderr, "execv failed: %s\n", strerror(errno));
        _exit(127);
    }
    g_child = pid;
    return pid;
}

/* Poll TCP connect until the server listens (up to ~2 s). Returns the
 * fd, or -1 on timeout. */
static int wait_listening(uint16_t port) {
    for (int i = 0; i < 40; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
            return fd;
        }
        close(fd);
        nap_ms(50);
    }
    return -1;
}

static void send_pkt(int fd, uint16_t opcode, uint16_t seq,
                     const uint8_t *payload, uint32_t len) {
    uint8_t buf[PROTO_HEADER_SIZE + PROTO_MAX_PAYLOAD];
    int n = proto_encode(buf, sizeof(buf), opcode, seq, payload, len);
    assert(n > 0);
    assert(net_send_all(fd, buf, (size_t)n) == 0);
}

static int recv_pkt(int fd, PacketHeader *hdr, uint8_t *payload, size_t cap) {
    return net_recv_packet(fd, hdr, payload, cap);
}

/* Read packets until a non-PING packet arrives, answering each PING
 * with PONG. A new connection is probed immediately (heartbeat unit),
 * so the first packet may be an unsolicited PING with empty payload —
 * net_recv_packet would return 0 for it. */
static void recv_response(int fd, PacketHeader *hdr, uint8_t *payload,
                          size_t cap) {
    for (;;) {
        int n = recv_pkt(fd, hdr, payload, cap);
        assert(n >= 0);
        if (hdr->opcode != OP_PING) {
            return;
        }
        send_pkt(fd, OP_PONG, 0, NULL, 0);
    }
}

/* --- slice 1: bad arguments -> usage + exit 2 --- */

static void test_bad_args_exit_2(void) {
    char *argv[] = {(char *)SERVER_BIN, (char *)"-x", NULL};
    pid_t pid = spawn_server(argv);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 2);
}

static void test_missing_port_value_exit_2(void) {
    char *argv[] = {(char *)SERVER_BIN, (char *)"-p", NULL};
    pid_t pid = spawn_server(argv);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 2);
}

/* --- slice 2: end-to-end register/login + graceful shutdown --- */

static void test_e2e_register_login_shutdown(void) {
    rm_db();
    clear_shm();

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", TEST_PORT);
    char *argv[] = {(char *)SERVER_BIN,
                    (char *)"-p", port_str,
                    (char *)"-w", (char *)"1",
                    NULL};
    pid_t pid = spawn_server(argv);

    int c = wait_listening(TEST_PORT);
    assert(c >= 0); /* server never came up */

    PacketHeader hdr;
    uint8_t resp[512];

    /* register */
    uint8_t payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "mainuser");
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, "Main");
    send_pkt(c, OP_REGISTER_REQ, 1, payload, n);
    recv_response(c, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_REGISTER_RESP);
    assert(rd_u16(resp) == 0); /* OK */

    /* login */
    n = 0;
    n += put_str(payload + n, "mainuser");
    n += put_str(payload + n, "pw-123");
    send_pkt(c, OP_LOGIN_REQ, 2, payload, n);
    recv_response(c, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_LOGIN_RESP);
    assert(rd_u16(resp) == 0);
    uint16_t ulen = rd_u16(resp + 6);
    assert(ulen == 4 && memcmp(resp + 8, "Main", 4) == 0);

    close(c);

    /* SIGTERM: graceful shutdown, exit 0 */
    assert(kill(pid, SIGTERM) == 0);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    g_child = -1;
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0);

    /* shm released */
    shm_gone();
    rm_db();
}

/* --- slice 3: a sent message is persisted by the Writer (6c-2) --- */

static uint32_t rd_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static int connect_to(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    assert(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    return fd;
}

/* register + login over fd; returns the user id */
static uint32_t sign_in(int fd, const char *account) {
    PacketHeader hdr;
    uint8_t resp[256], payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, account);
    n += put_str(payload + n, "pw-123");
    n += put_str(payload + n, account);
    send_pkt(fd, OP_REGISTER_REQ, 1, payload, n);
    recv_response(fd, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_REGISTER_RESP && rd_u16(resp) == 0);

    n = 0;
    n += put_str(payload + n, account);
    n += put_str(payload + n, "pw-123");
    send_pkt(fd, OP_LOGIN_REQ, 2, payload, n);
    recv_response(fd, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_LOGIN_RESP && rd_u16(resp) == 0);
    return rd_u32(resp + 2);
}

static void join_room(int fd, uint32_t room_id, uint16_t seq) {
    PacketHeader hdr;
    uint8_t resp[64], payload[16];
    payload[0] = (uint8_t)(room_id >> 24);
    payload[1] = (uint8_t)(room_id >> 16);
    payload[2] = (uint8_t)(room_id >> 8);
    payload[3] = (uint8_t)(room_id & 0xFF);
    uint32_t n = 4 + put_str(payload + 4, "");
    send_pkt(fd, OP_ROOM_JOIN_REQ, seq, payload, n);
    recv_response(fd, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ROOM_JOIN_RESP && rd_u16(resp) == 0);
}

static void send_text(int fd, uint32_t room_id, uint16_t seq,
                      const char *text) {
    PacketHeader hdr;
    uint8_t resp[64], payload[256];
    payload[0] = (uint8_t)(room_id >> 24);
    payload[1] = (uint8_t)(room_id >> 16);
    payload[2] = (uint8_t)(room_id >> 8);
    payload[3] = (uint8_t)(room_id & 0xFF);
    uint32_t n = 4 + put_str(payload + 4, text);
    send_pkt(fd, OP_MSG_SEND, seq, payload, n);
    recv_response(fd, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_MSG_ACK && rd_u16(resp) == 0);
}

static void test_e2e_messages_persisted(void) {
    rm_db();
    clear_shm();

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", TEST_PORT);
    char *argv[] = {(char *)SERVER_BIN, (char *)"-p", port_str,
                    (char *)"-w", (char *)"1", NULL};
    pid_t pid = spawn_server(argv);

    int a = wait_listening(TEST_PORT);
    assert(a >= 0);
    int b = connect_to(TEST_PORT);
    sign_in(a, "alice");
    sign_in(b, "bob");

    /* alice creates a public room; both join */
    PacketHeader hdr;
    uint8_t resp[64], payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "lobby");
    payload[n++] = 0;
    n += put_str(payload + n, "");
    send_pkt(a, OP_ROOM_CREATE_REQ, 3, payload, n);
    recv_response(a, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ROOM_CREATE_RESP && rd_u16(resp) == 0);
    uint32_t room = rd_u32(resp + 2);
    join_room(a, room, 4);
    join_room(b, room, 3);

    /* alice talks; bob hears it live */
    send_text(a, room, 5, "persist-1");
    uint8_t push[256];
    recv_response(b, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH && hdr.seq == 0);
    send_text(a, room, 6, "persist-2");
    recv_response(b, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH);

    /* history over the wire: the Writer commits in batches, so poll until
     * both messages are visible (it must happen within a couple of seconds) */
    uint32_t got = 0;
    for (int tries = 0; tries < 40 && got < 2; tries++) {
        uint8_t hp[8] = {(uint8_t)(room >> 24), (uint8_t)(room >> 16),
                         (uint8_t)(room >> 8), (uint8_t)room, 0, 0, 0, 0};
        send_pkt(a, OP_HISTORY_REQ, 9, hp, 8);
        uint8_t hr[1024];
        recv_response(a, &hdr, hr, sizeof(hr));
        assert(hdr.opcode == OP_HISTORY_RESP && rd_u16(hr) == 0);
        got = rd_u32(hr + 6);
        if (got < 2) nap_ms(50);
    }
    assert(got == 2);

    close(a);
    close(b);

    /* graceful shutdown must drain the Writer: no sleeping for its flush
     * window, the messages have to be on disk once the server has exited */
    assert(kill(pid, SIGTERM) == 0);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    g_child = -1;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    Db *db = NULL;
    assert(db_open("./build/chat.db", &db) == DB_OK);
    static DbHistoryMsg hist[DB_HISTORY_MAX];
    size_t count = 0;
    assert(db_load_history(db, room, 50, hist, &count) == DB_OK);
    assert(count == 2);
    assert(strcmp(hist[0].content, "persist-1") == 0);
    assert(strcmp(hist[0].sender_name, "alice") == 0);
    assert(strcmp(hist[1].content, "persist-2") == 0);
    assert(hist[0].server_ts_ms <= hist[1].server_ts_ms);
    db_close(db);

    shm_gone();
    rm_db();
}

/* --- slice 4: broadcast across Workers (docs/broadcast.md) --- */

static void test_e2e_cross_worker_broadcast(void) {
    rm_db();
    clear_shm();

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", TEST_PORT);
    char *argv[] = {(char *)SERVER_BIN, (char *)"-p", port_str,
                    (char *)"-w", (char *)"2", NULL};
    pid_t pid = spawn_server(argv);

    /* least-assigned dispatch: the first two connections land on different
     * Workers, so alice and bob can only hear each other via the Master */
    int a = wait_listening(TEST_PORT);
    assert(a >= 0);
    int b = connect_to(TEST_PORT);
    /* a push that never arrives must fail the test, not hang it */
    struct timeval tmo = {3, 0};
    assert(setsockopt(a, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo)) == 0);
    assert(setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo)) == 0);
    sign_in(a, "alice");
    sign_in(b, "bob");

    PacketHeader hdr;
    uint8_t resp[64], payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "lobby");
    payload[n++] = 0;
    n += put_str(payload + n, "");
    send_pkt(a, OP_ROOM_CREATE_REQ, 3, payload, n);
    recv_response(a, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ROOM_CREATE_RESP && rd_u16(resp) == 0);
    uint32_t room = rd_u32(resp + 2);
    join_room(a, room, 4);
    join_room(b, room, 3);

    send_text(a, room, 5, "across workers");
    uint8_t push[256];
    recv_response(b, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH && hdr.seq == 0);
    assert(rd_u32(push) == room);
    assert(rd_u16(push + 4) == 5 && memcmp(push + 6, "alice", 5) == 0);
    assert(rd_u16(push + 19) == 14 && memcmp(push + 21, "across workers", 14) == 0);

    /* and the other way round */
    send_text(b, room, 4, "pong");
    recv_response(a, &hdr, push, sizeof(push));
    assert(hdr.opcode == OP_MSG_PUSH && memcmp(push + 6, "bob", 3) == 0);

    close(a);
    close(b);
    assert(kill(pid, SIGTERM) == 0);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    g_child = -1;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    shm_gone();
    rm_db();
}

/* --- slice 5: shutdown drains the Writer queue (docs/writer.md 9) --- */

static void test_e2e_shutdown_drains_queue(void) {
    rm_db();
    clear_shm();

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", TEST_PORT);
    char *argv[] = {(char *)SERVER_BIN, (char *)"-p", port_str,
                    (char *)"-w", (char *)"1", NULL};
    pid_t pid = spawn_server(argv);

    int c = wait_listening(TEST_PORT);
    assert(c >= 0);
    struct timeval tmo = {5, 0};
    assert(setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo)) == 0);
    sign_in(c, "carol");

    PacketHeader hdr;
    uint8_t resp[64], payload[256];
    uint32_t n = 0;
    n += put_str(payload + n, "bulk");
    payload[n++] = 0;
    n += put_str(payload + n, "");
    send_pkt(c, OP_ROOM_CREATE_REQ, 3, payload, n);
    recv_response(c, &hdr, resp, sizeof(resp));
    assert(hdr.opcode == OP_ROOM_CREATE_RESP && rd_u16(resp) == 0);
    uint32_t room = rd_u32(resp + 2);
    join_room(c, room, 4);

    /* Far more than one Writer batch (100). A full queue answers
     * ERROR_RESP(QUEUE_FULL) instead of an ACK; only ACKed messages count. */
    char text[160];
    memset(text, 'z', sizeof(text));
    uint32_t acked = 0;
    for (uint32_t i = 0; i < 450; i++) {
        payload[0] = (uint8_t)(room >> 24);
        payload[1] = (uint8_t)(room >> 16);
        payload[2] = (uint8_t)(room >> 8);
        payload[3] = (uint8_t)room;
        snprintf(text, sizeof(text), "bulk-%u", i);
        text[strlen(text)] = 'z'; /* keep ~160 B of content */
        text[sizeof(text) - 1] = '\0';
        uint32_t m = 4 + put_str(payload + 4, text);
        send_pkt(c, OP_MSG_SEND, (uint16_t)(10 + i), payload, m);
        recv_response(c, &hdr, resp, sizeof(resp));
        if (hdr.opcode == OP_MSG_ACK) {
            assert(rd_u16(resp) == 0);
            acked++;
        } else {
            assert(hdr.opcode == OP_ERROR_RESP && rd_u16(resp) == 3);
        }
    }
    assert(acked > 100 && acked % 100 != 0); /* >1 batch, partial tail pending */

    /* no waiting for the 50 ms flush window: shut down right away */
    assert(kill(pid, SIGTERM) == 0);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    g_child = -1;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(c);

    sqlite3 *raw = NULL;
    assert(sqlite3_open_v2("./build/chat.db", &raw, SQLITE_OPEN_READONLY,
                           NULL) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    assert(sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM messages", -1, &st,
                              NULL) == SQLITE_OK);
    assert(sqlite3_step(st) == SQLITE_ROW);
    assert((uint32_t)sqlite3_column_int(st, 0) == acked);
    sqlite3_finalize(st);
    sqlite3_close(raw);

    shm_gone();
    rm_db();
}

/* 7. Runtime debug log flag (-d / --log-level) and invalid level exit 2. */
static void test_runtime_debug_flag(void) {
    /* Invalid --log-level exits 2 */
    char *bad_argv[] = {SERVER_BIN, "--log-level", "bogus", NULL};
    pid_t pid = spawn_server(bad_argv);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    g_child = -1;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 2);

    /* Valid -d flag: capture stderr and verify [DEBUG] line when compiled in */
    clear_shm();
    rm_db();
    int errpipe[2];
    assert(pipe(errpipe) == 0);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        dup2(errpipe[1], STDERR_FILENO);
        close(errpipe[0]);
        close(errpipe[1]);
        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%d", TEST_PORT);
        char *argv[] = {SERVER_BIN, "-p", port_str, "-w", "1", "-d", NULL};
        execv(SERVER_BIN, argv);
        _exit(127);
    }
    g_child = pid;
    close(errpipe[1]);

    int c = wait_listening(TEST_PORT);
    assert(c >= 0);
    /* Complete one round-trip so master has entered master_run() and armed signalfd. */
    send_pkt(c, OP_SERVER_INFO_REQ, 1, NULL, 0);
    PacketHeader rh;
    uint8_t rbuf[64];
    recv_response(c, &rh, rbuf, sizeof(rbuf));
    assert(rh.opcode == OP_SERVER_INFO_RESP);
    close(c);

    assert(kill(pid, SIGTERM) == 0);
    char errbuf[4096];
    size_t got = 0;
    for (;;) {
        ssize_t n = read(errpipe[0], errbuf + got, sizeof(errbuf) - 1 - got);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
        if (got >= sizeof(errbuf) - 1) {
            break;
        }
    }
    errbuf[got] = '\0';
    close(errpipe[0]);

    assert(waitpid(pid, &status, 0) == pid);
    g_child = -1;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
#if LOG_COMPILE_DEBUG
    assert(strstr(errbuf, "[DEBUG]") != NULL);
#else
    assert(strstr(errbuf, "[DEBUG]") == NULL);
#endif
    shm_gone();
    rm_db();
}

int main(void) {
    atexit(cleanup_child);
    clear_shm(); /* stale state from a crashed run */
    test_bad_args_exit_2();
    test_missing_port_value_exit_2();
    test_runtime_debug_flag();
    test_e2e_register_login_shutdown();
    test_e2e_messages_persisted();
    test_e2e_cross_worker_broadcast();
    test_e2e_shutdown_drains_queue();

    printf("test_server_main: all tests passed\n");
    return 0;
}
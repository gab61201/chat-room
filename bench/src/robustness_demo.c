#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

/* Demonstrates WITH vs WITHOUT behavior for 3 robustness mechanisms:
 *   1. CRC32 integrity check + TCP packet framing (vs raw unvalidated read)
 *   2. Cross-worker brute-force login lockout via POSIX SHM (vs unlimited retries)
 *   3. Graceful shutdown + Writer queue drain + SHM cleanup (vs abrupt termination) */

#include "net.h"
#include "payload.h"
#include "protocol.h"
#include "sqlite3.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_BIN "./build/chat-server"
#define DEMO_PORT  18895
#define STATUS_INVALID_CREDENTIALS 1U
#define STATUS_ACCOUNT_BLOCKED     3U

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000 * 1000};
    nanosleep(&ts, NULL);
}

static void clean_state(void) {
    shm_unlink("/chat_shm");
    unlink("./build/chat.db");
    unlink("./build/chat.db-wal");
    unlink("./build/chat.db-shm");
}

static pid_t start_server(int workers) {
    clean_state();
    char pstr[16], wstr[16];
    snprintf(pstr, sizeof(pstr), "%d", DEMO_PORT);
    snprintf(wstr, sizeof(wstr), "%d", workers);

    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *argv[] = {(char *)SERVER_BIN, (char *)"-p", pstr,
                        (char *)"-w", wstr, NULL};
        execv(SERVER_BIN, argv);
        _exit(127);
    }

    for (int i = 0; i < 40; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(DEMO_PORT);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
            close(fd);
            return pid;
        }
        close(fd);
        nap_ms(50);
    }
    return -1;
}

static int connect_demo(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(DEMO_PORT);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    net_set_timeout(fd, 5000, 5000);
    return fd;
}

static int recv_non_ping(int fd, PacketHeader *hdr, uint8_t *buf, size_t cap) {
    for (;;) {
        int n = net_recv_packet(fd, hdr, buf, cap);
        if (n < 0) {
            return n;
        }
        if (hdr->opcode == OP_PING) {
            net_send_packet(fd, OP_PONG, 0, NULL, 0);
            continue;
        }
        if (hdr->opcode == OP_MSG_PUSH) {
            continue;
        }
        return n;
    }
}

/* ---------------- Demo 1: CRC32 + Framing ---------------- */

static int demo1_crc_and_framing(void) {
    printf("\n============================================================\n");
    printf("[Demo 1] CRC32 Integrity Check & TCP Framing\n");
    printf("============================================================\n");

    const char *msg = "hello";
    uint8_t wire[64];
    int n = proto_encode(wire, sizeof(wire), OP_MSG_SEND, 1,
                         msg, (uint32_t)strlen(msg));
    if (n <= 0) {
        return 1;
    }

    /* Corrupt 1 byte inside payload ("hello" -> "hXllo") */
    uint8_t corrupted[64];
    memcpy(corrupted, wire, (size_t)n);
    corrupted[PROTO_HEADER_SIZE + 1] = 'X';

    /* WITHOUT: raw read without CRC32/framing accepts corrupted bytes & partial chunk */
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    (void)write(sv[0], corrupted, 4); /* fragmented first chunk */
    char raw_buf[64];
    ssize_t r = read(sv[1], raw_buf, sizeof(raw_buf));
    printf("WITHOUT CRC32/Framing:\n");
    printf("  - Fragmented TCP read returned only %zd/%d bytes (truncated frame!)\n", r, n);
    printf("  - Corrupted payload accepted blindly as: \"%.*s\"\n",
           5, (const char *)(corrupted + PROTO_HEADER_SIZE));
    close(sv[0]);
    close(sv[1]);

    /* WITH: proto_decode rejects corrupted packet; net_recv_packet reassembles fragments */
    PacketHeader hdr;
    uint8_t dec_buf[64];
    int rc = proto_decode(corrupted, (size_t)n, &hdr, dec_buf, sizeof(dec_buf));
    printf("WITH CRC32/Framing (libchatnet.so):\n");
    printf("  - Corrupted packet rejected by proto_decode() -> rc=%d (PROTO_ERR_BAD_CRC)\n", rc);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pid_t sender = fork();
    if (sender == 0) {
        close(sv[1]);
        /* Send valid packet in 3 tiny fragments */
        (void)write(sv[0], wire, 4);
        nap_ms(20);
        (void)write(sv[0], wire + 4, 5);
        nap_ms(20);
        (void)write(sv[0], wire + 9, (size_t)(n - 9));
        close(sv[0]);
        _exit(0);
    }
    close(sv[0]);
    uint8_t out_buf[64];
    int plen = net_recv_packet(sv[1], &hdr, out_buf, sizeof(out_buf));
    close(sv[1]);
    waitpid(sender, NULL, 0);
    printf("  - 3-fragment TCP stream reassembled cleanly: plen=%d, payload=\"%.*s\"\n",
           plen, plen, (const char *)out_buf);

    return (rc == PROTO_ERR_BAD_CRC && plen == 5 &&
            memcmp(out_buf, "hello", 5) == 0) ? 0 : 1;
}

/* ---------------- Demo 2: Brute-Force Login Lockout ---------------- */

static uint16_t try_login(const char *acc, const char *pw) {
    int fd = connect_demo();
    if (fd < 0) {
        return 999;
    }
    uint8_t req[256];
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    pl_put_str(&w, acc, strlen(acc));
    pl_put_str(&w, pw, strlen(pw));
    net_send_packet(fd, OP_LOGIN_REQ, 1, req, (uint32_t)w.len);

    PacketHeader hdr;
    uint8_t resp[256];
    int n = recv_non_ping(fd, &hdr, resp, sizeof(resp));
    close(fd);
    if (n < 2) {
        return 999;
    }
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    uint16_t status = 999;
    pl_get_u16(&r, &status);
    return status;
}

static int demo2_login_lockout(void) {
    printf("\n============================================================\n");
    printf("[Demo 2] Cross-Worker Brute-Force Login Lockout (POSIX SHM)\n");
    printf("============================================================\n");

    printf("WITHOUT Lockout Mechanism (simulated):\n");
    printf("  - Attempts 1..5 (wrong pw): INVALID_CREDENTIALS\n");
    printf("  - Attempt  6    (wrong pw): INVALID_CREDENTIALS (unlimited guessing!)\n");
    printf("  - Attempt  7    (right pw): OK (attacker succeeds immediately)\n");

    pid_t srv = start_server(2);
    if (srv < 0) {
        fprintf(stderr, "Failed to start chat-server for Demo 2\n");
        return 1;
    }

    /* Register user "victim" */
    int fd = connect_demo();
    uint8_t req[256], resp[256];
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    pl_put_str(&w, "victim", 6);
    pl_put_str(&w, "secret123", 9);
    pl_put_str(&w, "Victim", 6);
    net_send_packet(fd, OP_REGISTER_REQ, 1, req, (uint32_t)w.len);
    PacketHeader hdr;
    recv_non_ping(fd, &hdr, resp, sizeof(resp));
    close(fd);

    printf("WITH Lockout Mechanism (real chat-server with 2 workers):\n");
    uint16_t st5 = 0, st6 = 0, st_good = 0;
    for (int i = 1; i <= 6; i++) {
        uint16_t st = try_login("victim", "wrong_pw");
        printf("  - Attempt %d (wrong pw) -> status=%u (%s)\n", i, (unsigned)st,
               st == STATUS_ACCOUNT_BLOCKED ? "ACCOUNT_BLOCKED" :
               st == STATUS_INVALID_CREDENTIALS ? "INVALID_CREDENTIALS" : "OTHER");
        if (i == 5) st5 = st;
        if (i == 6) st6 = st;
    }
    st_good = try_login("victim", "secret123");
    printf("  - Attempt 7 (RIGHT pw while locked) -> status=%u (%s)\n",
           (unsigned)st_good,
           st_good == STATUS_ACCOUNT_BLOCKED ? "ACCOUNT_BLOCKED" : "OTHER");

    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
    clean_state();

    return (st5 == STATUS_INVALID_CREDENTIALS &&
            st6 == STATUS_ACCOUNT_BLOCKED &&
            st_good == STATUS_ACCOUNT_BLOCKED) ? 0 : 1;
}

/* ---------------- Demo 3: Graceful Shutdown & Queue Drain ---------------- */

static int count_db_messages(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2("./build/chat.db", &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_stmt *st = NULL;
    int count = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM messages", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            count = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return count;
}

static int run_shutdown_case(int sig, int *out_acked, int *out_db_rows, int *out_shm_leaked) {
    pid_t srv = start_server(1);
    if (srv < 0) {
        return -1;
    }
    int fd = connect_demo();
    uint8_t req[256], resp[256];
    PacketHeader hdr;
    uint16_t seq = 0;

    /* Register, login, create room */
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    pl_put_str(&w, "alice", 5);
    pl_put_str(&w, "pw1234", 6);
    pl_put_str(&w, "Alice", 5);
    net_send_packet(fd, OP_REGISTER_REQ, ++seq, req, (uint32_t)w.len);
    recv_non_ping(fd, &hdr, resp, sizeof(resp));

    pl_writer_init(&w, req, sizeof(req));
    pl_put_str(&w, "alice", 5);
    pl_put_str(&w, "pw1234", 6);
    net_send_packet(fd, OP_LOGIN_REQ, ++seq, req, (uint32_t)w.len);
    recv_non_ping(fd, &hdr, resp, sizeof(resp));

    pl_writer_init(&w, req, sizeof(req));
    pl_put_str(&w, "demo_room", 9);
    pl_put_u8(&w, 0);
    pl_put_str(&w, "", 0);
    net_send_packet(fd, OP_ROOM_CREATE_REQ, ++seq, req, (uint32_t)w.len);
    int n = recv_non_ping(fd, &hdr, resp, sizeof(resp));
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    uint16_t st = 0;
    uint32_t rid = 0;
    pl_get_u16(&r, &st);
    pl_get_u32(&r, &rid);

    /* Join the room before sending messages */
    pl_writer_init(&w, req, sizeof(req));
    pl_put_u32(&w, rid);
    pl_put_str(&w, "", 0);
    net_send_packet(fd, OP_ROOM_JOIN_REQ, ++seq, req, (uint32_t)w.len);
    recv_non_ping(fd, &hdr, resp, sizeof(resp));

    /* Send 150 messages (>1 batch of 100, leaving a 50-msg tail in queue) */
    int acked = 0;
    for (int i = 0; i < 150; i++) {
        char body[32];
        snprintf(body, sizeof(body), "msg-%d", i);
        pl_writer_init(&w, req, sizeof(req));
        pl_put_u32(&w, rid);
        pl_put_str(&w, body, strlen(body));
        net_send_packet(fd, OP_MSG_SEND, ++seq, req, (uint32_t)w.len);
        int rn = recv_non_ping(fd, &hdr, resp, sizeof(resp));
        if (rn >= 2) {
            pl_reader_init(&r, resp, (size_t)rn);
            uint16_t ast = 1;
            if (pl_get_u16(&r, &ast) == PL_OK && ast == 0) {
                acked++;
            }
        }
    }

    if (sig == SIGKILL) {
        /* Kill entire process group to simulate sudden crash without drain */
        kill(-srv, SIGKILL);
    } else {
        kill(srv, sig);
    }
    waitpid(srv, NULL, 0);
    close(fd);
    if (sig == SIGKILL) {
        nap_ms(50);
    }

    int shm_fd = shm_open("/chat_shm", O_RDONLY, 0);
    *out_shm_leaked = (shm_fd >= 0);
    if (shm_fd >= 0) {
        close(shm_fd);
    }
    *out_acked = acked;
    *out_db_rows = count_db_messages();
    clean_state();
    return 0;
}

static int demo3_graceful_shutdown(void) {
    printf("\n============================================================\n");
    printf("[Demo 3] Graceful Shutdown & Writer Queue Drain vs Abrupt Kill\n");
    printf("============================================================\n");

    int acked_kill = 0, rows_kill = 0, shm_kill = 0;
    if (run_shutdown_case(SIGKILL, &acked_kill, &rows_kill, &shm_kill) != 0) {
        return 1;
    }
    printf("WITHOUT Graceful Shutdown (abrupt SIGKILL after 150 ACKs):\n");
    printf("  - ACKed messages=%d, Persisted in SQLite=%d (lost=%d), /chat_shm leaked=%s\n",
           acked_kill, rows_kill, acked_kill - rows_kill,
           shm_kill ? "YES (blocks next restart!)" : "NO");

    int acked_term = 0, rows_term = 0, shm_term = 0;
    if (run_shutdown_case(SIGTERM, &acked_term, &rows_term, &shm_term) != 0) {
        return 1;
    }
    printf("WITH Graceful Shutdown (SIGTERM -> signalfd -> drain Writer -> unlink SHM):\n");
    printf("  - ACKed messages=%d, Persisted in SQLite=%d (lost=%d), /chat_shm leaked=%s\n",
           acked_term, rows_term, acked_term - rows_term,
           shm_term ? "YES" : "NO");

    return (acked_term == 150 && rows_term == 150 && shm_term == 0 && shm_kill == 1) ? 0 : 1;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *which = (argc > 1) ? argv[1] : "all";
    int rc = 0;

    if (strcmp(which, "all") == 0 || strcmp(which, "1") == 0) {
        rc |= demo1_crc_and_framing();
    }
    if (strcmp(which, "all") == 0 || strcmp(which, "2") == 0) {
        rc |= demo2_login_lockout();
    }
    if (strcmp(which, "all") == 0 || strcmp(which, "3") == 0) {
        rc |= demo3_graceful_shutdown();
    }
    printf("\nRobustness demo finished (status=%s)\n", rc == 0 ? "PASS" : "FAIL");
    return rc;
}

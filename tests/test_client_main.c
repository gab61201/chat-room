#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

/* Black-box test for chat-room (docs/client_main.md §6): fork + exec the
 * real binary, feed stdin through a pipe, collect stdout / stderr / exit
 * code. Status queries use an in-test fake server (the real server does
 * not implement OP_SERVER_INFO_REQ yet); register / login use the real
 * chat-server. */

#include "net.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CLIENT_BIN "./build/chat-room"
#define SERVER_BIN "./build/chat-server"
#define TEST_PORT  18892

/* ---------------- running chat-room ---------------- */

typedef struct {
    int exit_code; /* -1 if killed by a signal */
    char out[4096];
    char err[4096];
} RunResult;

static void read_all(int fd, char *buf, size_t cap) {
    size_t got = 0;
    for (;;) {
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
        if (got == cap - 1) {
            break;
        }
    }
    buf[got] = '\0';
}

/* Runs chat-room with argv (argv[0] is filled in) and the given stdin.
 * Outputs are small, so collecting them after waitpid cannot deadlock. */
static void run_client(const char *const args[], const char *input,
                       RunResult *r) {
    int in[2], out[2], err[2];
    assert(pipe(in) == 0 && pipe(out) == 0 && pipe(err) == 0);

    char *argv[16];
    int argc = 0;
    argv[argc++] = (char *)CLIENT_BIN;
    for (int i = 0; args[i] != NULL; ++i) {
        argv[argc++] = (char *)args[i];
    }
    argv[argc] = NULL;

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(in[0], STDIN_FILENO);
        dup2(out[1], STDOUT_FILENO);
        dup2(err[1], STDERR_FILENO);
        close(in[0]); close(in[1]);
        close(out[0]); close(out[1]);
        close(err[0]); close(err[1]);
        execv(CLIENT_BIN, argv);
        fprintf(stderr, "execv failed: %s\n", strerror(errno));
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    close(err[1]);

    size_t len = strlen(input);
    if (len > 0) {
        ssize_t w = write(in[1], input, len);
        (void)w; /* the client may exit before reading everything */
    }
    close(in[1]);

    read_all(out[0], r->out, sizeof r->out);
    read_all(err[0], r->err, sizeof r->err);
    close(out[0]);
    close(err[0]);

    int status;
    assert(waitpid(pid, &status, 0) == pid);
    r->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* ---------------- helpers ---------------- */

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000 * 1000};
    nanosleep(&ts, NULL);
}

static int listen_loopback(uint16_t *port, int do_listen) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    if (do_listen) {
        assert(listen(fd, 4) == 0);
    }
    socklen_t alen = sizeof a;
    assert(getsockname(fd, (struct sockaddr *)&a, &alen) == 0);
    *port = ntohs(a.sin_port);
    return fd;
}

static void port_str(uint16_t port, char *buf, size_t cap) {
    snprintf(buf, cap, "%u", (unsigned)port);
}

/* ---------------- fake server (status query) ---------------- */

typedef enum { FAKE_INFO, FAKE_ERROR } FakeMode;

/* Forks a one-shot fake server on a loopback port: sends a PING like the
 * real server, answers the first OP_SERVER_INFO_REQ, then waits for EOF. */
static pid_t spawn_fake(FakeMode mode, uint16_t *port) {
    int lfd = listen_loopback(port, 1);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            _exit(1);
        }
        net_set_timeout(fd, 3000, 3000);
        net_send_packet(fd, OP_PING, 0, NULL, 0);
        PacketHeader h;
        uint8_t buf[256];
        for (;;) {
            int n = net_recv_packet(fd, &h, buf, sizeof buf);
            if (n < 0) {
                _exit(0);
            }
            if (h.opcode != OP_SERVER_INFO_REQ) {
                continue; /* PONG */
            }
            if (mode == FAKE_INFO) {
                const uint8_t r[16] = {
                    0, 0, 0, 3,
                    0, 0, 0, 2,
                    0, 0, 0, 1, 0, 0, 0, 5 /* 4294967301 */
                };
                net_send_packet(fd, OP_SERVER_INFO_RESP, h.seq, r, 16);
            } else {
                const uint8_t e[] = {0x00, 0x05, 0x00, 0x0F,
                                     'n', 'o', 't', ' ', 'i', 'm', 'p', 'l',
                                     'e', 'm', 'e', 'n', 't', 'e', 'd'};
                net_send_packet(fd, OP_ERROR_RESP, h.seq, e, sizeof e);
            }
        }
    }
    close(lfd);
    return pid;
}

static void reap(pid_t pid) {
    int status;
    waitpid(pid, &status, 0);
}

/* ---------------- real server ---------------- */

static pid_t g_server = -1;

static void rm_db(void) {
    unlink("./build/chat.db");
    unlink("./build/chat.db-wal");
    unlink("./build/chat.db-shm");
}

static void stop_server(void) {
    if (g_server > 0) {
        kill(g_server, SIGTERM);
        int status;
        waitpid(g_server, &status, 0);
        g_server = -1;
    }
    shm_unlink("/chat_shm");
    rm_db();
}

static void start_server(void) {
    shm_unlink("/chat_shm");
    rm_db();
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
        }
        execl(SERVER_BIN, SERVER_BIN, "-h", "127.0.0.1", "-p", "18892",
              "-w", "1", (char *)NULL);
        _exit(127);
    }
    g_server = pid;
    atexit(stop_server);

    for (int i = 0; i < 40; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(TEST_PORT);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        int ok = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
        close(fd);
        if (ok) {
            return;
        }
        nap_ms(50);
    }
    assert(!"chat-server did not start listening");
}

/* ---------------- tests ---------------- */

static void test_usage_errors(void) {
    RunResult r;
    const char *unknown[] = {"-x", NULL};
    run_client(unknown, "", &r);
    assert(r.exit_code == 2);
    assert(strstr(r.err, "用法") != NULL);

    const char *bad_port[] = {"-p", "0", NULL};
    run_client(bad_port, "", &r);
    assert(r.exit_code == 2);

    const char *big_port[] = {"-p", "65536", NULL};
    run_client(big_port, "", &r);
    assert(r.exit_code == 2);

    const char *missing[] = {"-p", NULL};
    run_client(missing, "", &r);
    assert(r.exit_code == 2);

    const char *both[] = {"-r", "-l", NULL};
    run_client(both, "", &r);
    assert(r.exit_code == 2);
    assert(strstr(r.err, "用法") != NULL);
}

static void test_unreachable_server(void) {
    uint16_t port;
    int fd = listen_loopback(&port, 0); /* bound, not listening */
    char p[8];
    port_str(port, p, sizeof p);

    RunResult r;
    const char *args[] = {"-h", "127.0.0.1", "-p", p, NULL};
    run_client(args, "", &r);
    assert(r.exit_code == 3);
    assert(r.err[0] != '\0');
    close(fd);
}

static void test_status_query(void) {
    uint16_t port;
    pid_t fake = spawn_fake(FAKE_INFO, &port);
    char p[8];
    port_str(port, p, sizeof p);

    RunResult r;
    const char *args[] = {"-p", p, NULL};
    run_client(args, "", &r);
    reap(fake);
    assert(r.exit_code == 0);
    assert(strstr(r.out, "線上人數：3\n") != NULL);
    assert(strstr(r.out, "聊天室數：2\n") != NULL);
    assert(strstr(r.out, "總請求數：4294967301\n") != NULL);
}

static void test_status_query_server_error(void) {
    uint16_t port;
    pid_t fake = spawn_fake(FAKE_ERROR, &port);
    char p[8];
    port_str(port, p, sizeof p);

    RunResult r;
    const char *args[] = {"-p", p, NULL};
    run_client(args, "", &r);
    reap(fake);
    assert(r.exit_code == 3);
    assert(strstr(r.err, "伺服器錯誤 5：not implemented") != NULL);
}

/* Local input checks fail before connecting: point at an unreachable
 * port, so a connection attempt would show up as exit 3 instead of 1. */
static void test_local_input_checks(void) {
    uint16_t port;
    int fd = listen_loopback(&port, 0);
    char p[8];
    port_str(port, p, sizeof p);
    const char *reg[] = {"-p", p, "-r", NULL};
    const char *login[] = {"-p", p, "-l", NULL};
    RunResult r;

    run_client(reg, "alice\nsecret\nsecreT\nAlice\n", &r); /* mismatch */
    assert(r.exit_code == 1);
    assert(r.err[0] != '\0');

    run_client(reg, "\nsecret\nsecret\nAlice\n", &r); /* empty account */
    assert(r.exit_code == 1);

    run_client(reg, "alice\nsecret\nsecret\n\n", &r); /* empty username */
    assert(r.exit_code == 1);

    char long_acc[128];
    memset(long_acc, 'a', 65);
    strcpy(long_acc + 65, "\nsecret\nsecret\nAlice\n");
    run_client(reg, long_acc, &r); /* 65-byte account */
    assert(r.exit_code == 1);

    run_client(reg, "alice\nsecret\n", &r); /* EOF before all fields */
    assert(r.exit_code == 1);

    run_client(login, "alice\n", &r); /* EOF before password */
    assert(r.exit_code == 1);

    run_client(login, "", &r);
    assert(r.exit_code == 1);

    close(fd);
}

static void test_register_and_login_real_server(void) {
    start_server();
    const char *reg[] = {"-h", "127.0.0.1", "-p", "18892", "-r", NULL};
    const char *login[] = {"-h", "127.0.0.1", "-p", "18892", "-l", NULL};
    RunResult r;

    /* CRLF line endings are accepted too */
    run_client(reg, "carol\r\npw1234\r\npw1234\r\nCarol\r\n", &r);
    assert(r.exit_code == 0);
    assert(strstr(r.out, "註冊成功：user_id = ") != NULL);

    run_client(reg, "carol\npw1234\npw1234\nCarol\n", &r);
    assert(r.exit_code == 1);
    assert(strstr(r.err, "帳號已被使用") != NULL);

    run_client(login, "carol\npw1234\n", &r);
    assert(r.exit_code == 0);
    assert(strstr(r.out, "登入成功：Carol（user_id = ") != NULL);
    /* prompts go to stderr, never stdout */
    assert(strstr(r.out, "密碼") == NULL);

    run_client(login, "carol\nwrong\n", &r);
    assert(r.exit_code == 1);
    assert(strstr(r.err, "帳號或密碼錯誤") != NULL);

    stop_server();
}

static void test_runtime_debug_flag(void) {
    RunResult r;
    const char *bad[] = {"--log-level", "bogus", NULL};
    run_client(bad, "", &r);
    assert(r.exit_code == 2);

    uint16_t port = 0;
    int lfd = listen_loopback(&port, 1);
    pid_t srv = fork();
    assert(srv >= 0);
    if (srv == 0) {
        alarm(5);
        int c = accept(lfd, NULL, NULL);
        close(lfd);
        assert(c >= 0);
        PacketHeader req_hdr;
        uint8_t req_body[64];
        assert(net_recv_packet(c, &req_hdr, req_body, sizeof req_body) == 0);
        assert(req_hdr.opcode == OP_SERVER_INFO_REQ);
        uint8_t resp[16] = {0,0,0,1, 0,0,0,2, 0,0,0,0,0,0,0,3};
        assert(net_send_packet(c, OP_SERVER_INFO_RESP, req_hdr.seq,
                               resp, sizeof resp) == 0);
        close(c);
        _exit(0);
    }
    close(lfd);

    char pstr[16];
    snprintf(pstr, sizeof pstr, "%u", port);
    const char *dbg[] = {"-h", "127.0.0.1", "-p", pstr, "-d", NULL};
    run_client(dbg, "", &r);
    if (r.exit_code != 0) {
        kill(srv, SIGKILL);
    }
    int st;
    assert(waitpid(srv, &st, 0) == srv);
    assert(r.exit_code == 0);
#if LOG_COMPILE_DEBUG
    assert(strstr(r.err, "[DEBUG]") != NULL);
#else
    assert(strstr(r.err, "[DEBUG]") == NULL);
#endif
}

int main(void) {
    signal(SIGPIPE, SIG_IGN); /* client may exit before reading stdin */
    alarm(60);                /* never hang the test run */

    test_usage_errors();
    test_runtime_debug_flag();
    test_unreachable_server();
    test_status_query();
    test_status_query_server_error();
    test_local_input_checks();
    test_register_and_login_real_server();
    printf("test_client_main: all tests passed\n");
    return 0;
}

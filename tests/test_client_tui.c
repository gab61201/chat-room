#define _DEFAULT_SOURCE /* forkpty, memmem */

#include "net.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Black-box test of the chat screen (docs/client_tui.md §6): runs
 * build/chat-room -l in an 80x24 pseudo-terminal against a forked fake
 * server, types like a user, and checks both the packets the server got
 * and what appeared on the screen. */

#define CHAT_ROOM "./build/chat-room"

/* ---------------- fake server ---------------- */

static int listen_loopback(uint16_t *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    assert(listen(fd, 4) == 0);
    socklen_t alen = sizeof a;
    assert(getsockname(fd, (struct sockaddr *)&a, &alen) == 0);
    *port = ntohs(a.sin_port);
    return fd;
}

/* Next non-PONG packet; exits the server child with fail_code if it is
 * not `want`. */
static int expect_op(int fd, uint16_t want, PacketHeader *h,
                     uint8_t *buf, size_t cap, int fail_code) {
    for (;;) {
        int n = net_recv_packet(fd, h, buf, cap);
        if (n < 0) {
            _exit(fail_code);
        }
        if (h->opcode == OP_PONG) {
            continue;
        }
        if (h->opcode != want) {
            _exit(fail_code);
        }
        return n;
    }
}

static void send_login_ok(int fd, uint16_t seq) {
    const uint8_t ok[] = {0, 0, 0, 0, 0, 1, 0, 5, 'A', 'l', 'i', 'c', 'e'};
    net_send_packet(fd, OP_LOGIN_RESP, seq, ok, sizeof ok);
}

typedef enum { SCRIPT_CHAT, SCRIPT_HANGUP } Script;

/* Exit codes: 0 = whole script seen, 10+ = step that went wrong. */
static void fake_server(int lfd, Script script) {
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) {
        _exit(9);
    }
    net_set_timeout(fd, 10000, 3000);
    net_send_packet(fd, OP_PING, 0, NULL, 0); /* like the real server */

    PacketHeader h;
    uint8_t buf[512];
    expect_op(fd, OP_LOGIN_REQ, &h, buf, sizeof buf, 10);
    send_login_ok(fd, h.seq);
    if (script == SCRIPT_HANGUP) {
        /* A FIN, not close(): closing with the client's PONG still unread
         * would send an RST, which the client reports as an I/O error.
         * Then wait for the client to hang up too. */
        shutdown(fd, SHUT_WR);
        while (net_recv_packet(fd, &h, buf, sizeof buf) >= 0) {
        }
        _exit(0);
    }

    expect_op(fd, OP_ROOM_LIST_REQ, &h, buf, sizeof buf, 11);
    const uint8_t list[] = {
        0, 0, 0, 0, 0, 1,
        0, 0, 0, 7, 0, 5, 'l', 'o', 'b', 'b', 'y', 0, 0, 0, 2, 0
    };
    net_send_packet(fd, OP_ROOM_LIST_RESP, h.seq, list, sizeof list);

    int n = expect_op(fd, OP_ROOM_JOIN_REQ, &h, buf, sizeof buf, 18);
    const uint8_t room7[] = {0, 0, 0, 7};
    if (n < 4 || memcmp(buf, room7, 4) != 0) {
        _exit(12);
    }
    const uint8_t joined[] = {0, 0, 0, 0, 0, 2};
    net_send_packet(fd, OP_ROOM_JOIN_RESP, h.seq, joined, sizeof joined);

    expect_op(fd, OP_HISTORY_REQ, &h, buf, sizeof buf, 13);
    const uint8_t hist[] = {
        0, 0, 0, 0, 0, 7, 0, 0, 0, 1,
        0, 3, 'B', 'o', 'b', 0, 0, 0, 0, 0, 0, 0xEA, 0x60,
        0, 9, 'e', 'a', 'r', 'l', 'y', '-', 'm', 's', 'g'
    };
    net_send_packet(fd, OP_HISTORY_RESP, h.seq, hist, sizeof hist);

    n = expect_op(fd, OP_MSG_SEND, &h, buf, sizeof buf, 14);
    const uint8_t said[] = {0, 0, 0, 7, 0, 5, 'h', 'e', 'l', 'l', 'o'};
    if (n != (int)sizeof said || memcmp(buf, said, sizeof said) != 0) {
        _exit(15);
    }
    const uint8_t ack[] = {0, 0, 0, 0, 0, 0, 0, 1, 0xD4, 0xC0};
    net_send_packet(fd, OP_MSG_ACK, h.seq, ack, sizeof ack);

    const uint8_t push[] = {0, 0, 0, 7, 0, 3, 'B', 'o', 'b',
                            0, 0, 0, 0, 0, 0, 0xEA, 0x60,
                            0, 13, 'p', 'u', 's', 'h', 'e', 'd', '-',
                            'b', 'y', '-', 'b', 'o', 'b'};
    net_send_packet(fd, OP_MSG_PUSH, 0, push, sizeof push);

    expect_op(fd, OP_LOGOUT, &h, buf, sizeof buf, 16);
    /* the client hangs up after logging out */
    if (net_recv_packet(fd, &h, buf, sizeof buf) >= 0) {
        _exit(17);
    }
    _exit(0);
}

static pid_t spawn_server(Script script, uint16_t *port) {
    int lfd = listen_loopback(port);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        fake_server(lfd, script);
    }
    close(lfd);
    return pid;
}

/* ---------------- terminal side ---------------- */

typedef struct {
    int master;
    pid_t pid;
    char out[1 << 18]; /* everything the client wrote to the terminal */
    size_t len;
} Term;

static Term g_term;

static void term_start(Term *t, uint16_t port) {
    char port_s[8];
    snprintf(port_s, sizeof port_s, "%u", (unsigned)port);
    struct winsize ws = {.ws_row = 24, .ws_col = 80};
    t->len = 0;
    t->pid = forkpty(&t->master, NULL, NULL, &ws);
    assert(t->pid >= 0);
    if (t->pid == 0) {
        setenv("TERM", "xterm", 1);
        setenv("LANG", "C.UTF-8", 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        setenv("TZ", "UTC", 1);
        execl(CHAT_ROOM, CHAT_ROOM, "-p", port_s, "-l", (char *)NULL);
        _exit(127);
    }
}

/* Reads terminal output until `needle` appears after offset `from`, or
 * the timeout passes. Returns 1 if seen. */
static int term_wait(Term *t, size_t from, const char *needle, int ms) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (t->len > from &&
            memmem(t->out + from, t->len - from, needle, strlen(needle))) {
            return 1;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long spent = (now.tv_sec - start.tv_sec) * 1000 +
                     (now.tv_nsec - start.tv_nsec) / 1000000;
        if (spent >= ms) {
            return 0;
        }
        struct pollfd p = {t->master, POLLIN, 0};
        if (poll(&p, 1, (int)(ms - spent)) <= 0) {
            continue;
        }
        ssize_t n = read(t->master, t->out + t->len, sizeof t->out - t->len);
        if (n <= 0) {
            return 0; /* client gone */
        }
        t->len += (size_t)n;
    }
}

static void term_type(Term *t, const char *s) {
    assert(write(t->master, s, strlen(s)) == (ssize_t)strlen(s));
}

/* Collects remaining output and the exit code. */
static int term_finish(Term *t) {
    term_wait(t, t->len, "\x01never\x01", 3000);
    int status;
    pid_t r = waitpid(t->pid, &status, 0);
    assert(r == t->pid);
    close(t->master);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int server_result(pid_t pid) {
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void dump_on_fail(int ok, const Term *t) {
    if (!ok) {
        fprintf(stderr, "---- terminal output ----\n%.*s\n----\n",
                (int)t->len, t->out);
    }
    assert(ok);
}

static void login(Term *t) {
    dump_on_fail(term_wait(t, 0, "Account", 5000), t);
    term_type(t, "alice\n");
    dump_on_fail(term_wait(t, 0, "Password", 5000), t);
    term_type(t, "secret\n");
}

/* ---------------- tests ---------------- */

static void test_chat_session(void) {
    uint16_t port;
    pid_t srv = spawn_server(SCRIPT_CHAT, &port);
    Term *t = &g_term;
    term_start(t, port);
    login(t);

    /* the chat screen is up: status line shows we are in no room */
    dump_on_fail(term_wait(t, 0, "No room joined", 5000), t);

    size_t mark = t->len;
    term_type(t, "/join lobby\r");
    dump_on_fail(term_wait(t, mark, "early-msg", 5000), t);

    mark = t->len;
    term_type(t, "hello\r");
    dump_on_fail(term_wait(t, mark, "pushed-by-bob", 5000), t);

    term_type(t, "/quit\r");
    int code = term_finish(t);
    if (code != 0) {
        dump_on_fail(0, t);
    }
    assert(server_result(srv) == 0);
}

static void test_ctrl_c_quits(void) {
    /* Ctrl-C in the chat screen logs out cleanly instead of killing the
     * process with the terminal still in raw mode. The hang-up script
     * cannot be used (it disconnects), so reuse the chat script up to the
     * join and expect the server to fail its next step. */
    uint16_t port;
    pid_t srv = spawn_server(SCRIPT_CHAT, &port);
    Term *t = &g_term;
    term_start(t, port);
    login(t);
    dump_on_fail(term_wait(t, 0, "No room joined", 5000), t);
    term_type(t, "\x03");
    assert(term_finish(t) == 0);
    /* the server wanted ROOM_LIST but got LOGOUT */
    assert(server_result(srv) == 11);
}

static void test_server_hangup(void) {
    uint16_t port;
    pid_t srv = spawn_server(SCRIPT_HANGUP, &port);
    Term *t = &g_term;
    term_start(t, port);
    login(t);
    dump_on_fail(term_wait(t, 0, "press any key to exit", 5000), t);
    term_type(t, "x");
    int code = term_finish(t);
    if (code != 3) {
        dump_on_fail(0, t);
    }
    const char *want = "Disconnected from server: Server closed the connection";
    dump_on_fail(memmem(t->out, t->len, want, strlen(want)) != NULL, t);
    assert(server_result(srv) == 0);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_chat_session();
    test_ctrl_c_quits();
    test_server_hangup();
    printf("test_client_tui: all tests passed\n");
    return 0;
}

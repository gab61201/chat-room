#define _POSIX_C_SOURCE 200809L

#include "app.h"
#include "net.h"

#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* The app runs over a real CliLink on a socketpair. A scripted fake
 * server thread answers requests in order; for each step it reads one
 * request, records it, and replies unless the step has no response. */

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ---------------- log helpers ---------------- */

typedef struct {
    const char *needle;
    int found;
    int lines;
} Search;

static void search_fn(void *ctx, const char *line) {
    Search *s = ctx;
    s->lines++;
    if (s->needle != NULL && strstr(line, s->needle) != NULL) {
        s->found = 1;
    }
}

static int log_has(AppLog *log, const char *needle) {
    Search s = {needle, 0, 0};
    applog_tail(log, APP_LOG_LINES, search_fn, &s);
    return s.found;
}

static int log_wait(AppLog *log, const char *needle) {
    for (int i = 0; i < 200; ++i) {
        if (log_has(log, needle)) {
            return 1;
        }
        nap_ms(10);
    }
    return 0;
}

/* ---------------- fixture ---------------- */

typedef struct {
    CliConn c;
    CliLink l;
    App app;
    int srv;
} Fixture;

static void fx_start(Fixture *f) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    cli_conn_init_fd(&f->c, fds[0], 1000);
    f->srv = fds[1];
    assert(net_set_timeout(f->srv, 2000, 2000) == 0);
    assert(app_init(&f->app, &f->l, "Alice") == 0);
    CliLinkHandlers h = app_handlers(&f->app);
    assert(cli_link_start(&f->l, &f->c, &h, 0) == CLI_OK);
}

static void fx_end(Fixture *f) {
    cli_link_stop(&f->l);
    cli_close(&f->c);
    if (f->srv >= 0) {
        close(f->srv);
    }
    app_destroy(&f->app);
}

static void assert_nothing_sent(Fixture *f) {
    nap_ms(20);
    uint8_t b;
    assert(recv(f->srv, &b, 1, MSG_DONTWAIT) < 0);
}

/* ---------------- scripted fake server ---------------- */

typedef struct {
    uint16_t resp_op; /* 0 = no response (e.g. OP_ROOM_LEAVE) */
    uint8_t resp[256];
    uint32_t resp_len;
    /* recorded request */
    uint16_t req_op;
    uint8_t req[256];
    uint32_t req_len;
} Step;

typedef struct {
    int srv;
    Step steps[4];
    int nsteps;
    int done;
    pthread_t t;
} Script;

static void *script_main(void *arg) {
    Script *s = arg;
    for (int i = 0; i < s->nsteps; ++i) {
        Step *st = &s->steps[i];
        PacketHeader h;
        int n = net_recv_packet(s->srv, &h, st->req, sizeof st->req);
        if (n < 0) {
            return NULL;
        }
        st->req_op = h.opcode;
        st->req_len = (uint32_t)n;
        if (st->resp_op != 0) {
            net_send_packet(s->srv, st->resp_op, h.seq, st->resp,
                            st->resp_len);
        }
        s->done = i + 1;
    }
    return NULL;
}

static void script_init(Script *s, Fixture *f) {
    memset(s, 0, sizeof *s);
    s->srv = f->srv;
}

static void script_add(Script *s, uint16_t resp_op, const uint8_t *resp,
                       uint32_t len) {
    Step *st = &s->steps[s->nsteps++];
    st->resp_op = resp_op;
    if (len > 0) {
        memcpy(st->resp, resp, len);
    }
    st->resp_len = len;
}

static void script_start(Script *s) {
    assert(pthread_create(&s->t, NULL, script_main, s) == 0);
}

static void script_join(Script *s) {
    pthread_join(s->t, NULL);
    assert(s->done == s->nsteps);
}

/* LIST with room #7 "lobby" (also includes "lobby2" to test exact match). */
static const uint8_t LIST_LOBBY[] = {
    0, 0, 0, 0, 0, 2,
    0, 0, 0, 8, 0, 6, 'l', 'o', 'b', 'b', 'y', '2', 0, 0, 0, 1, 0,
    0, 0, 0, 7, 0, 5, 'l', 'o', 'b', 'b', 'y', 0, 0, 0, 2, 0
};
static const uint8_t LIST_DEV[] = {
    0, 0, 0, 0, 0, 1,
    0, 0, 0, 9, 0, 3, 'd', 'e', 'v', 0, 0, 0, 1, 0
};
/* JOIN OK (2 members) + HISTORY with one message from Bob at 00:01 UTC. */
static const uint8_t JOIN_OK[] = {0, 0, 0, 0, 0, 2};
static const uint8_t HISTORY_7[] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x03, 'B', 'o', 'b',
    0, 0, 0, 0, 0, 0, 0xEA, 0x60, /* 60000 ms = 00:01 */
    0x00, 0x05, 'e', 'a', 'r', 'l', 'y'
};

static void join_room_7(Fixture *f) {
    Script s;
    script_init(&s, f);
    script_add(&s, OP_ROOM_LIST_RESP, LIST_LOBBY, sizeof LIST_LOBBY);
    script_add(&s, OP_ROOM_JOIN_RESP, JOIN_OK, sizeof JOIN_OK);
    script_add(&s, OP_HISTORY_RESP, HISTORY_7, sizeof HISTORY_7);
    script_start(&s);
    app_submit(&f->app, "/join lobby");
    script_join(&s);
    assert(s.steps[0].req_op == OP_ROOM_LIST_REQ);
    assert(s.steps[1].req_op == OP_ROOM_JOIN_REQ);
    assert(s.steps[2].req_op == OP_HISTORY_REQ);
    const uint8_t hist_req[] = {0, 0, 0, 7, 0, 0, 0, 50};
    assert(s.steps[2].req_len == 8 && memcmp(s.steps[2].req, hist_req, 8) == 0);
}

/* ---------------- AppLog ---------------- */

typedef struct {
    char lines[8][32];
    int n;
} Collect;

static void collect_fn(void *ctx, const char *line) {
    Collect *c = ctx;
    snprintf(c->lines[c->n++], sizeof c->lines[0], "%s", line);
}

static void test_applog(void) {
    AppLog log;
    assert(applog_init(&log) == 0);
    assert(applog_version(&log) == 0);

    struct pollfd p = {applog_wake_fd(&log), POLLIN, 0};
    assert(poll(&p, 1, 0) == 0); /* nothing yet */

    applog_append(&log, "one");
    applog_append(&log, "two\nthree %d", 3);
    assert(applog_version(&log) == 3);
    assert(poll(&p, 1, 0) == 1); /* woken */
    applog_drain_wake(&log);
    assert(poll(&p, 1, 0) == 0);

    Collect c = {.n = 0};
    assert(applog_tail(&log, 2, collect_fn, &c) == 2);
    assert(strcmp(c.lines[0], "two") == 0 && strcmp(c.lines[1], "three 3") == 0);

    /* overflow drops the oldest */
    for (int i = 0; i < APP_LOG_LINES; ++i) {
        applog_append(&log, "x%d", i);
    }
    c.n = 0;
    assert(applog_tail(&log, 1, collect_fn, &c) == 1);
    char want[16];
    snprintf(want, sizeof want, "x%d", APP_LOG_LINES - 1);
    assert(strcmp(c.lines[0], want) == 0);
    Search s = {"one", 0, 0};
    applog_tail(&log, APP_LOG_LINES * 2, search_fn, &s);
    assert(s.lines == APP_LOG_LINES && !s.found);

    applog_destroy(&log);
}

static void test_format_message(void) {
    static CliMessage m;
    m.room_id = 9;
    snprintf(m.sender, sizeof m.sender, "Bob");
    m.ts_ms = (13ULL * 3600 + 5 * 60) * 1000; /* 13:05 UTC */
    snprintf(m.content, sizeof m.content, "hi");
    char buf[128];
    app_format_message(&m, 0, buf, sizeof buf);
    assert(strcmp(buf, "[13:05] Bob: hi") == 0);
    app_format_message(&m, 1, buf, sizeof buf);
    assert(strcmp(buf, "[13:05] #9 Bob: hi") == 0);
}

/* ---------------- commands ---------------- */

static void test_rejected_without_room(void) {
    Fixture f;
    fx_start(&f);
    app_submit(&f.app, "hello");
    assert(log_has(&f.app.log, "! Not in a room; use /join <name> first"));
    app_submit(&f.app, "/leave");
    assert(log_has(&f.app.log, "! Not in any room"));
    app_submit(&f.app, "/history");
    assert_nothing_sent(&f);
    assert(app_room(&f.app) == 0);
    fx_end(&f);
}

static void test_join_and_say(void) {
    Fixture f;
    fx_start(&f);
    join_room_7(&f);
    assert(app_room(&f.app) == 7);
    assert(log_has(&f.app.log, "Joined lobby (2 members)"));
    assert(log_has(&f.app.log, "[00:01] Bob: early"));

    Script s;
    script_init(&s, &f);
    /* status 0 + ts 120000 ms (00:02) */
    const uint8_t ack[10] = {0, 0, 0, 0, 0, 0, 0, 0x01, 0xD4, 0xC0};
    script_add(&s, OP_MSG_ACK, ack, sizeof ack);
    script_start(&s);
    app_submit(&f.app, "hi all");
    script_join(&s);
    const uint8_t req[] = {0, 0, 0, 7, 0, 6, 'h', 'i', ' ', 'a', 'l', 'l'};
    assert(s.steps[0].req_op == OP_MSG_SEND);
    assert(s.steps[0].req_len == sizeof req);
    assert(memcmp(s.steps[0].req, req, sizeof req) == 0);
    assert(log_has(&f.app.log, "[00:02] Alice: hi all"));

    fx_end(&f);
}

static void test_switch_room_leaves_previous(void) {
    Fixture f;
    fx_start(&f);
    join_room_7(&f);

    Script s;
    script_init(&s, &f);
    /* resolve room name, join the new room first, then leave the old one */
    script_add(&s, OP_ROOM_LIST_RESP, LIST_DEV, sizeof LIST_DEV);
    script_add(&s, OP_ROOM_JOIN_RESP, JOIN_OK, sizeof JOIN_OK);
    script_add(&s, 0, NULL, 0); /* ROOM_LEAVE 7, no response */
    const uint8_t empty_hist[] = {0, 0, 0, 0, 0, 9, 0, 0, 0, 0};
    script_add(&s, OP_HISTORY_RESP, empty_hist, sizeof empty_hist);
    script_start(&s);
    app_submit(&f.app, "/join dev");
    script_join(&s);
    const uint8_t leave7[] = {0, 0, 0, 7};
    assert(s.steps[0].req_op == OP_ROOM_LIST_REQ);
    assert(s.steps[1].req_op == OP_ROOM_JOIN_REQ);
    assert(s.steps[2].req_op == OP_ROOM_LEAVE);
    assert(memcmp(s.steps[2].req, leave7, 4) == 0);
    assert(s.steps[3].req_op == OP_HISTORY_REQ);
    assert(app_room(&f.app) == 9);

    /* /leave */
    script_init(&s, &f);
    script_add(&s, 0, NULL, 0);
    script_start(&s);
    app_submit(&f.app, "/leave");
    script_join(&s);
    assert(s.steps[0].req_op == OP_ROOM_LEAVE);
    assert(app_room(&f.app) == 0);
    assert(log_has(&f.app.log, "Left dev"));

    fx_end(&f);
}

static void test_join_failure_keeps_room(void) {
    Fixture f;
    fx_start(&f);
    Script s;
    script_init(&s, &f);
    script_add(&s, OP_ROOM_LIST_RESP, LIST_LOBBY, sizeof LIST_LOBBY);
    const uint8_t wrong[] = {0x00, 0x07};
    script_add(&s, OP_ROOM_JOIN_RESP, wrong, sizeof wrong);
    script_start(&s);
    app_submit(&f.app, "/join lobby bad");
    script_join(&s);
    assert(log_has(&f.app.log, "! Incorrect room password"));
    assert(app_room(&f.app) == 0);

    /* unknown room name */
    script_init(&s, &f);
    const uint8_t none[] = {0, 0, 0, 0, 0, 0};
    script_add(&s, OP_ROOM_LIST_RESP, none, sizeof none);
    script_start(&s);
    app_submit(&f.app, "/join ghost");
    script_join(&s);
    assert(log_has(&f.app.log, "! Room does not exist"));
    assert(app_room(&f.app) == 0);
    fx_end(&f);
}

static void test_list_and_create(void) {
    Fixture f;
    fx_start(&f);
    Script s;
    script_init(&s, &f);
    const uint8_t list[] = {
        0, 0, 0, 0, 0, 2,
        0, 0, 0, 1, 0, 5, 'l', 'o', 'b', 'b', 'y', 0, 0, 0, 3, 0,
        0, 0, 0, 7, 0, 3, 'v', 'i', 'p', 0, 0, 0, 1, 1
    };
    script_add(&s, OP_ROOM_LIST_RESP, list, sizeof list);
    const uint8_t created[] = {0, 0, 0, 0, 0, 8};
    script_add(&s, OP_ROOM_CREATE_RESP, created, sizeof created);
    script_start(&s);
    app_submit(&f.app, "/list");
    app_submit(&f.app, "/create dev pw");
    script_join(&s);
    assert(log_has(&f.app.log, "Rooms (2):"));
    assert(log_has(&f.app.log, "  lobby (3 members)"));
    assert(log_has(&f.app.log, "  vip (1 members) [private]"));
    const uint8_t create_req[] = {0, 3, 'd', 'e', 'v', 1, 0, 2, 'p', 'w'};
    assert(s.steps[1].req_len == sizeof create_req);
    assert(memcmp(s.steps[1].req, create_req, sizeof create_req) == 0);
    assert(log_has(&f.app.log, "Created room dev; type /join dev to join"));

    /* empty list */
    script_init(&s, &f);
    const uint8_t none[] = {0, 0, 0, 0, 0, 0};
    script_add(&s, OP_ROOM_LIST_RESP, none, sizeof none);
    script_start(&s);
    app_submit(&f.app, "/list zzz");
    script_join(&s);
    assert(log_has(&f.app.log, "No matching rooms"));
    fx_end(&f);
}

static void test_help_error_quit(void) {
    Fixture f;
    fx_start(&f);
    app_submit(&f.app, "/help");
    assert(log_has(&f.app.log, "/join <name> [password]"));
    app_submit(&f.app, "/nope");
    assert(log_has(&f.app.log, "! Unknown command: /nope"));
    app_submit(&f.app, "   ");
    assert(!app_should_quit(&f.app));
    app_submit(&f.app, "/quit");
    assert(app_should_quit(&f.app));
    assert_nothing_sent(&f);
    fx_end(&f);
}

static void test_server_error_text(void) {
    Fixture f;
    fx_start(&f);
    Script s;
    script_init(&s, &f);
    const uint8_t err[] = {0, 2, 0, 14, 'l', 'o', 'g', 'i', 'n', ' ',
                           'r', 'e', 'q', 'u', 'i', 'r', 'e', 'd'};
    script_add(&s, OP_ERROR_RESP, err, sizeof err);
    script_start(&s);
    app_submit(&f.app, "/list");
    script_join(&s);
    assert(log_has(&f.app.log, "! Server error 2: login required"));
    fx_end(&f);
}

/* ---------------- pushes and disconnect ---------------- */

static void test_push_and_disconnect(void) {
    Fixture f;
    fx_start(&f);
    join_room_7(&f);

    const uint8_t same[] = {0, 0, 0, 7, 0, 3, 'B', 'o', 'b',
                            0, 0, 0, 0, 0, 0, 0xEA, 0x60, 0, 2, 'y', 'o'};
    assert(net_send_packet(f.srv, OP_MSG_PUSH, 0, same, sizeof same) == 0);
    assert(log_wait(&f.app.log, "[00:01] Bob: yo"));

    const uint8_t other[] = {0, 0, 0, 9, 0, 3, 'C', 'a', 't',
                             0, 0, 0, 0, 0, 0, 0xEA, 0x60, 0, 2, 'h', 'i'};
    assert(net_send_packet(f.srv, OP_MSG_PUSH, 0, other, sizeof other) == 0);
    assert(log_wait(&f.app.log, "[00:01] #9 Cat: hi"));

    const uint8_t err[] = {0, 4, 0, 4, 'b', 'y', 'e', '!'};
    assert(net_send_packet(f.srv, OP_ERROR_RESP, 0, err, sizeof err) == 0);
    assert(log_wait(&f.app.log, "! Server error 4: bye!"));

    close(f.srv);
    f.srv = -1;
    assert(log_wait(&f.app.log, "! Disconnected from server: Server closed the connection"));
    assert(app_disconnected(&f.app) == CLI_ERR_CLOSED);
    fx_end(&f);
}

int main(void) {
    setenv("TZ", "UTC", 1);
    tzset();
    test_applog();
    test_format_message();
    test_rejected_without_room();
    test_join_and_say();
    test_switch_room_leaves_previous();
    test_join_failure_keeps_room();
    test_list_and_create();
    test_help_error_quit();
    test_server_error_text();
    test_push_and_disconnect();
    printf("test_app: all tests passed\n");
    return 0;
}

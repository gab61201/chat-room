#define _POSIX_C_SOURCE 200809L

#include "app.h"

#include "command.h"
#include "protocol.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LIST_MAX        50 /* rooms shown by /list */
#define JOIN_HISTORY    50 /* messages loaded after /join */

/* ================= AppLog ================= */

int applog_init(AppLog *log) {
    memset(log, 0, sizeof *log);
    if (pipe(log->wake) != 0) {
        return -1;
    }
    for (int i = 0; i < 2; ++i) {
        fcntl(log->wake[i], F_SETFL, fcntl(log->wake[i], F_GETFL) | O_NONBLOCK);
        fcntl(log->wake[i], F_SETFD, FD_CLOEXEC);
    }
    pthread_mutex_init(&log->mu, NULL);
    return 0;
}

void applog_destroy(AppLog *log) {
    for (size_t i = 0; i < log->count; ++i) {
        free(log->lines[(log->head + i) % APP_LOG_LINES]);
    }
    close(log->wake[0]);
    close(log->wake[1]);
    pthread_mutex_destroy(&log->mu);
}

/* Adds one line, dropping the oldest when full (caller holds mu). */
static void push_line(AppLog *log, const char *s, size_t n) {
    char *line = malloc(n + 1);
    if (line == NULL) {
        return;
    }
    memcpy(line, s, n);
    line[n] = '\0';
    if (log->count == APP_LOG_LINES) {
        free(log->lines[log->head]);
        log->head = (log->head + 1) % APP_LOG_LINES;
        log->count--;
    }
    log->lines[(log->head + log->count) % APP_LOG_LINES] = line;
    log->count++;
    log->version++;
}

void applog_append(AppLog *log, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    char *text = malloc((size_t)n + 1);
    if (text == NULL) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(text, (size_t)n + 1, fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&log->mu);
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (nl == NULL && len == 0 && p != text) {
            break; /* trailing newline: no empty last line */
        }
        push_line(log, p, len);
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    pthread_mutex_unlock(&log->mu);
    free(text);

    char b = 1;
    (void)!write(log->wake[1], &b, 1); /* full pipe is fine: already woken */
}

size_t applog_tail(AppLog *log, size_t n,
                   void (*fn)(void *ctx, const char *line), void *ctx) {
    pthread_mutex_lock(&log->mu);
    size_t k = n < log->count ? n : log->count;
    size_t start = log->count - k;
    for (size_t i = 0; i < k; ++i) {
        fn(ctx, log->lines[(log->head + start + i) % APP_LOG_LINES]);
    }
    pthread_mutex_unlock(&log->mu);
    return k;
}

uint64_t applog_version(AppLog *log) {
    pthread_mutex_lock(&log->mu);
    uint64_t v = log->version;
    pthread_mutex_unlock(&log->mu);
    return v;
}

int applog_wake_fd(const AppLog *log) {
    return log->wake[0];
}

void applog_drain_wake(AppLog *log) {
    char buf[64];
    while (read(log->wake[0], buf, sizeof buf) > 0) {
    }
}

/* ================= formatting ================= */

void app_format_message(const CliMessage *m, int show_room,
                        char *buf, size_t cap) {
    time_t t = (time_t)(m->ts_ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    if (show_room) {
        snprintf(buf, cap, "[%02d:%02d] #%u %s: %s", tm.tm_hour, tm.tm_min,
                 (unsigned)m->room_id, m->sender, m->content);
    } else {
        snprintf(buf, cap, "[%02d:%02d] %s: %s", tm.tm_hour, tm.tm_min,
                 m->sender, m->content);
    }
}

/* A formatted message: time + room + names + content, with room to spare. */
#define MSG_LINE_CAP (32 + CLI_USERNAME_MAX + CLI_CONTENT_MAX)

static void log_message(App *a, const CliMessage *m, int show_room) {
    char *line = malloc(MSG_LINE_CAP);
    if (line == NULL) {
        return;
    }
    app_format_message(m, show_room, line, MSG_LINE_CAP);
    applog_append(&a->log, "%s", line);
    free(line);
}

/* Logs a failed request: business status (> 0) or CliError (< 0). */
static void log_failure(App *a, int rc) {
    if (rc > 0) {
        const char *t = cli_status_text(rc);
        if (t != NULL) {
            applog_append(&a->log, "! %s", t);
        } else {
            applog_append(&a->log, "! Failed (status = %d)", rc);
        }
    } else if (rc == CLI_ERR_SERVER) {
        const CliConn *c = a->link->conn;
        applog_append(&a->log, "! Server error %u: %s",
                      (unsigned)c->last_err_code, c->last_err_msg);
    } else {
        const char *t = cli_error_text(rc);
        applog_append(&a->log, "! %s", t != NULL ? t : "Network error");
    }
}

/* ================= commands ================= */

static void do_say(App *a, const char *text) {
    uint32_t room = atomic_load(&a->room_id);
    if (room == 0) {
        applog_append(&a->log, "! Not in a room; use /join <name> first");
        return;
    }
    uint64_t ts = 0;
    int rc = cli_msg_send(a->link, room, text, &ts);
    if (rc != 0) {
        log_failure(a, rc);
        return;
    }
    /* The server does not push our own message back (docs/client_app.md
     * §3), so log it from the ACK. */
    static CliMessage m;
    m.room_id = room;
    snprintf(m.sender, sizeof m.sender, "%s", a->username);
    m.ts_ms = ts;
    snprintf(m.content, sizeof m.content, "%s", text);
    log_message(a, &m, 0);
}

static void do_list(App *a, const char *keyword) {
    CliRoom rooms[LIST_MAX];
    size_t n = 0;
    int rc = cli_room_list(a->link, keyword, rooms, LIST_MAX, &n);
    if (rc != 0) {
        log_failure(a, rc);
        return;
    }
    if (n == 0) {
        applog_append(&a->log, "No matching rooms");
        return;
    }
    applog_append(&a->log, "Rooms (%zu):", n);
    for (size_t i = 0; i < n; ++i) {
        applog_append(&a->log, "  %s (%u members)%s", rooms[i].name,
                      (unsigned)rooms[i].member_count,
                      rooms[i].is_private ? " [private]" : "");
    }
}

static void do_create(App *a, const char *name, const char *password) {
    uint32_t id = 0;
    int rc = cli_room_create(a->link, name, password[0] != '\0', password, &id);
    if (rc != 0) {
        log_failure(a, rc);
        return;
    }
    applog_append(&a->log, "Created room %s; type /join %s to join",
                  name, name);
}

static void do_history(App *a, uint32_t room, uint32_t limit) {
    CliMessage *msgs = calloc(CLI_HISTORY_MAX, sizeof *msgs);
    if (msgs == NULL) {
        log_failure(a, CLI_ERR_IO);
        return;
    }
    size_t n = 0;
    int rc = cli_history(a->link, room, limit, msgs, CLI_HISTORY_MAX, &n);
    if (rc != 0) {
        log_failure(a, rc);
    } else {
        applog_append(&a->log, "── %s last %zu messages ──", a->room_name, n);
        for (size_t i = 0; i < n; ++i) {
            log_message(a, &msgs[i], 0);
        }
    }
    free(msgs);
}

static void do_join(App *a, const char *name, const char *password) {
    CliRoom rooms[LIST_MAX];
    size_t n = 0;
    int rc = cli_room_list(a->link, name, rooms, LIST_MAX, &n);
    if (rc != 0) {
        log_failure(a, rc);
        return;
    }
    uint32_t room = 0;
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(rooms[i].name, name) == 0) {
            room = rooms[i].room_id;
            break;
        }
    }
    if (room == 0) {
        log_failure(a, 5); /* STATUS_ROOM_NOT_FOUND */
        return;
    }
    uint32_t members = 0;
    rc = cli_room_join(a->link, room, password, &members);
    if (rc != 0) {
        log_failure(a, rc); /* still in the previous room */
        return;
    }
    /* Joined first, so a failed join never leaves us roomless. */
    uint32_t prev = atomic_exchange(&a->room_id, room);
    snprintf(a->room_name, sizeof a->room_name, "%.*s", CLI_ROOM_NAME_MAX, name);
    if (prev != 0 && prev != room) {
        cli_room_leave(a->link, prev);
    }
    applog_append(&a->log, "Joined %s (%u members)", name, (unsigned)members);
    do_history(a, room, JOIN_HISTORY);
}

static void do_leave(App *a) {
    uint32_t room = atomic_exchange(&a->room_id, 0);
    if (room == 0) {
        applog_append(&a->log, "! Not in any room");
        return;
    }
    char prev_name[CLI_ROOM_NAME_MAX + 1];
    snprintf(prev_name, sizeof prev_name, "%s", a->room_name);
    a->room_name[0] = '\0';
    int rc = cli_room_leave(a->link, room);
    if (rc != CLI_OK) {
        log_failure(a, rc);
        return;
    }
    applog_append(&a->log, "Left %s", prev_name);
}

void app_submit(App *a, const char *line) {
    static Command cmd; /* ~4.3 KiB; app_submit runs on one thread */
    cmd_parse(line, &cmd);
    switch (cmd.kind) {
    case CMD_EMPTY:
        break;
    case CMD_ERROR:
        applog_append(&a->log, "! %s", cmd.error);
        break;
    case CMD_SAY:
        do_say(a, cmd.text);
        break;
    case CMD_LIST:
        do_list(a, cmd.text);
        break;
    case CMD_CREATE:
        do_create(a, cmd.text, cmd.password);
        break;
    case CMD_JOIN:
        do_join(a, cmd.text, cmd.password);
        break;
    case CMD_LEAVE:
        do_leave(a);
        break;
    case CMD_HISTORY: {
        uint32_t room = atomic_load(&a->room_id);
        if (room == 0) {
            applog_append(&a->log, "! Not in any room");
        } else {
            do_history(a, room, cmd.number);
        }
        break;
    }
    case CMD_HELP:
        applog_append(&a->log, "%s", cmd_help_text());
        break;
    case CMD_QUIT:
        atomic_store(&a->quit, 1);
        break;
    }
}

/* ================= receiver-thread handlers ================= */

static void on_push(void *ctx, uint16_t op, const uint8_t *p, uint32_t len) {
    App *a = ctx;
    if (op == OP_MSG_PUSH) {
        CliMessage *m = malloc(sizeof *m);
        if (m == NULL) {
            return;
        }
        if (cli_parse_push(p, len, m) == CLI_OK) {
            log_message(a, m, m->room_id != atomic_load(&a->room_id));
        } else {
            applog_append(&a->log, "! Received malformed push message");
        }
        free(m);
    } else if (op == OP_ERROR_RESP) {
        uint16_t code = 0;
        char msg[257];
        if (cli_parse_error(p, len, &code, msg, sizeof msg) == CLI_OK) {
            applog_append(&a->log, "! Server error %u: %s", (unsigned)code, msg);
        } else {
            applog_append(&a->log, "! Server error");
        }
    }
}

static void on_disconnect(void *ctx, int reason) {
    App *a = ctx;
    atomic_store(&a->disconnected, reason);
    const char *t = cli_error_text(reason);
    applog_append(&a->log, "! Disconnected from server: %s",
                  t != NULL ? t : "unknown reason");
}

/* ================= app ================= */

int app_init(App *a, CliLink *link, const char *username) {
    if (a == NULL || link == NULL || username == NULL) {
        return -1;
    }
    a->link = link;
    snprintf(a->username, sizeof a->username, "%s", username);
    atomic_init(&a->room_id, 0);
    a->room_name[0] = '\0';
    atomic_init(&a->quit, 0);
    atomic_init(&a->disconnected, 0);
    return applog_init(&a->log);
}

void app_destroy(App *a) {
    applog_destroy(&a->log);
}

CliLinkHandlers app_handlers(App *a) {
    CliLinkHandlers h = {on_push, on_disconnect, a};
    return h;
}

int app_should_quit(const App *a) {
    return atomic_load(&((App *)a)->quit);
}

int app_disconnected(const App *a) {
    return atomic_load(&((App *)a)->disconnected);
}

uint32_t app_room(const App *a) {
    return atomic_load(&((App *)a)->room_id);
}

const char *app_room_name(const App *a) {
    return a->room_name;
}

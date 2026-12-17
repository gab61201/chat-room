#ifndef CHAT_CLIENT_APP_H
#define CHAT_CLIENT_APP_H

#include "chat.h"
#include "link.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/* Application layer behind the chat screen (docs/client_app.md): runs
 * commands, turns pushes and results into log lines. No terminal I/O. */

#define APP_LOG_LINES 1000

typedef struct {
    pthread_mutex_t mu;
    char *lines[APP_LOG_LINES]; /* ring of heap strings */
    size_t head;                /* index of the oldest line */
    size_t count;
    uint64_t version;           /* +1 per appended line */
    int wake[2];                /* pipe: a byte per append */
} AppLog;

typedef struct {
    CliLink *link;
    char username[CLI_USERNAME_MAX + 1];
    AppLog log;
    atomic_uint room_id;   /* current room, 0 = none */
    char room_name[CLI_ROOM_NAME_MAX + 1]; /* current room name (UI thread) */
    atomic_int quit;       /* set by /quit */
    atomic_int disconnected; /* 0 or the CliError reason */
} App;

/* --- log --- */
int applog_init(AppLog *log);
void applog_destroy(AppLog *log);
/* printf-style; the text is split into lines at '\n'. */
void applog_append(AppLog *log, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
/* Calls fn for the last n lines, oldest first, with the lock held (fn
 * must not call applog_*). Returns the number of calls. */
size_t applog_tail(AppLog *log, size_t n,
                   void (*fn)(void *ctx, const char *line), void *ctx);
uint64_t applog_version(AppLog *log);
/* Readable when lines were appended since the last drain. */
int applog_wake_fd(const AppLog *log);
void applog_drain_wake(AppLog *log);

/* --- app --- */
int app_init(App *a, CliLink *link, const char *username);
void app_destroy(App *a);
/* Handlers for cli_link_start: pushes and disconnects go to the log. */
CliLinkHandlers app_handlers(App *a);
/* Handles one input line (UI thread). */
void app_submit(App *a, const char *line);
int app_should_quit(const App *a);
int app_disconnected(const App *a);
uint32_t app_room(const App *a);
const char *app_room_name(const App *a);

/* "[HH:MM] sender: content", or "[HH:MM] #room sender: content" when
 * show_room is set. Local time. */
void app_format_message(const CliMessage *m, int show_room,
                        char *buf, size_t cap);

#endif /* CHAT_CLIENT_APP_H */

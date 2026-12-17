#define _XOPEN_SOURCE 700
#define _XOPEN_SOURCE_EXTENDED 1
#define NCURSES_WIDECHAR 1

#include "tui.h"

#include "tui_text.h"

#include <limits.h>
#include <locale.h>
#include <ncurses.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

/* ================= drawing ================= */

/* Copies of the newest log lines, taken under the log lock and drawn
 * after it is released. */
typedef struct {
    char **lines;
    size_t n;
    size_t cap;
} Snapshot;

static void snap_fn(void *ctx, const char *line) {
    Snapshot *s = ctx;
    if (s->n < s->cap) {
        s->lines[s->n] = strdup(line);
        if (s->lines[s->n] != NULL) {
            s->n++;
        }
    }
}

static void snap_free(Snapshot *s) {
    for (size_t i = 0; i < s->n; ++i) {
        free(s->lines[i]);
    }
    free(s->lines);
}

/* Draws the log bottom-up into rows [top, top + height). Each log line
 * takes at least one row, so `height` lines are always enough. */
static void draw_log(App *a, int top, int height, int width) {
    if (height <= 0 || width <= 0) {
        return;
    }
    Snapshot s = {calloc((size_t)height, sizeof(char *)), 0, (size_t)height};
    if (s.lines == NULL) {
        return;
    }
    applog_tail(&a->log, (size_t)height, snap_fn, &s);

    size_t *starts = malloc((size_t)height * sizeof *starts);
    size_t *lens = malloc((size_t)height * sizeof *lens);
    if (starts != NULL && lens != NULL) {
        int row = top + height; /* one past the last row still free */
        for (size_t i = s.n; i-- > 0 && row > top;) {
            size_t rows = tui_wrap(s.lines[i], width, starts, lens,
                                   (size_t)height);
            if (rows > (size_t)height) {
                rows = (size_t)height; /* keep the first screenful */
            }
            /* rows that fit below `top`, taking the line's tail */
            size_t skip = rows > (size_t)(row - top)
                              ? rows - (size_t)(row - top) : 0;
            row -= (int)(rows - skip);
            for (size_t r = skip; r < rows; ++r) {
                mvaddnstr(row + (int)(r - skip), 0, s.lines[i] + starts[r],
                          (int)lens[r]);
            }
        }
    }
    free(starts);
    free(lens);
    snap_free(&s);
}

static void draw(App *a, const TuiInput *in, int disconnected) {
    erase();

    /* status line */
    attron(A_REVERSE);
    mvhline(0, 0, ' ', COLS);
    if (disconnected) {
        mvprintw(0, 0, " chat-room │ Disconnected, press any key to exit");
    } else {
        uint32_t room = app_room(a);
        if (room != 0) {
            mvprintw(0, 0, " chat-room │ %s │ %s", a->username,
                     app_room_name(a));
        } else {
            mvprintw(0, 0, " chat-room │ %s │ No room joined", a->username);
        }
    }
    attroff(A_REVERSE);

    draw_log(a, 1, LINES - 2, COLS);

    /* input line: the tail that fits after "> " */
    int room_for_text = COLS - 3; /* keep the cursor on screen */
    if (room_for_text < 1) {
        room_for_text = 1;
    }
    mvaddstr(LINES - 1, 0, "> ");
    addstr(in->buf + tui_tail_fit(in->buf, room_for_text));
    refresh();
}

/* ================= input ================= */

/* What a key did: nothing more to do, or the UI must stop. */
typedef enum { KEY_GO_ON, KEY_STOP } KeyResult;

static void submit(App *a, TuiInput *in) {
    char *line = strdup(in->buf);
    tui_input_clear(in);
    if (line != NULL) {
        app_submit(a, line);
        free(line);
    }
}

static KeyResult handle_char(App *a, TuiInput *in, wint_t wc) {
    switch (wc) {
    case L'\r':
    case L'\n':
        submit(a, in);
        return KEY_GO_ON;
    case 127:
    case 8:
        tui_input_backspace(in);
        return KEY_GO_ON;
    case 3: /* Ctrl-C: raw mode delivers it as a character */
        app_submit(a, "/quit");
        return KEY_STOP;
    case 4: /* Ctrl-D quits only on an empty line, like a shell */
        if (in->len == 0) {
            app_submit(a, "/quit");
            return KEY_STOP;
        }
        return KEY_GO_ON;
    default:
        break;
    }
    if (wc < 32) {
        return KEY_GO_ON; /* other control characters */
    }
    char mb[MB_LEN_MAX];
    mbstate_t st;
    memset(&st, 0, sizeof st);
    size_t n = wcrtomb(mb, (wchar_t)wc, &st);
    if (n != (size_t)-1) {
        tui_input_add(in, mb, n); /* over the limit: dropped */
    }
    return KEY_GO_ON;
}

static KeyResult handle_key(App *a, TuiInput *in, wint_t key) {
    switch (key) {
    case KEY_ENTER:
        submit(a, in);
        break;
    case KEY_BACKSPACE:
        tui_input_backspace(in);
        break;
    default:
        break; /* KEY_RESIZE and the rest: the next draw handles it */
    }
    return KEY_GO_ON;
}

/* Handles every key waiting in ncurses' queue. */
static KeyResult read_keys(App *a, TuiInput *in) {
    wint_t wc;
    int r;
    while ((r = get_wch(&wc)) != ERR) {
        KeyResult k = r == KEY_CODE_YES ? handle_key(a, in, wc)
                                        : handle_char(a, in, wc);
        if (k == KEY_STOP || app_should_quit(a)) {
            return KEY_STOP;
        }
    }
    return KEY_GO_ON;
}

/* ================= main loop ================= */

/* After a disconnect: show it and wait for any key (or the terminal
 * going away). */
static void wait_any_key(App *a, const TuiInput *in) {
    for (;;) {
        draw(a, in, 1);
        struct pollfd p = {STDIN_FILENO, POLLIN, 0};
        if (poll(&p, 1, -1) < 0) {
            continue; /* EINTR, e.g. a resize */
        }
        if (p.revents & (POLLHUP | POLLERR)) {
            return;
        }
        wint_t wc;
        int got = 0;
        int r;
        while ((r = get_wch(&wc)) != ERR) {
            if (!(r == KEY_CODE_YES && wc == KEY_RESIZE)) {
                got = 1;
            }
        }
        if (got) {
            return;
        }
    }
}

int tui_run(App *a) {
    static TuiInput in; /* 4 KiB, one UI per process */
    tui_input_clear(&in);

    setlocale(LC_ALL, "");
    initscr();
    raw();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);

    int result = 0;
    for (;;) {
        if (app_should_quit(a)) {
            break;
        }
        int reason = app_disconnected(a);
        if (reason != 0) {
            wait_any_key(a, &in);
            result = reason;
            break;
        }
        draw(a, &in, 0);

        struct pollfd p[2] = {
            {STDIN_FILENO, POLLIN, 0},
            {applog_wake_fd(&a->log), POLLIN, 0},
        };
        if (poll(p, 2, -1) < 0) {
            /* EINTR: a resize; get_wch below picks up KEY_RESIZE */
            p[0].revents = POLLIN;
            p[1].revents = 0;
        }
        if (p[1].revents & POLLIN) {
            applog_drain_wake(&a->log);
        }
        if (p[0].revents & (POLLHUP | POLLERR)) {
            app_submit(a, "/quit"); /* the terminal went away */
            break;
        }
        if ((p[0].revents & POLLIN) && read_keys(a, &in) == KEY_STOP) {
            break;
        }
    }

    endwin();
    return result;
}

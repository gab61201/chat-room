#ifndef CHAT_CLIENT_TUI_H
#define CHAT_CLIENT_TUI_H

#include "app.h"

/* Full-screen chat UI on ncurses (docs/client_tui.md). Draws the app's
 * log, edits the input line and hands each line to app_submit. Must run
 * on the only thread that touches the terminal.
 *
 * Returns 0 after /quit (or Ctrl-C / Ctrl-D on an empty line, or the
 * terminal going away), or the CliError that ended the connection once
 * the user has pressed a key to leave. The terminal is restored either
 * way. */
int tui_run(App *a);

#endif /* CHAT_CLIENT_TUI_H */

#ifndef CHAT_CLIENT_TUI_TEXT_H
#define CHAT_CLIENT_TUI_TEXT_H

#include <stddef.h>

/* Terminal-independent text helpers for the chat screen
 * (docs/client_tui.md §4): input-line editing and display-width aware
 * wrapping of UTF-8 text. Needs a UTF-8 LC_CTYPE for widths. */

#define TUI_INPUT_MAX 4096

typedef struct {
    char buf[TUI_INPUT_MAX + 1];
    size_t len;
} TuiInput;

void tui_input_clear(TuiInput *in);
/* Appends n bytes (one character); 0, or -1 if it does not fit. */
int tui_input_add(TuiInput *in, const char *utf8, size_t n);
/* Removes the last UTF-8 character, if any. */
void tui_input_backspace(TuiInput *in);

/* Display width of the first n bytes of s. */
int tui_text_width(const char *s, size_t n);
/* Splits s into rows of at most width columns without splitting a
 * character. Writes up to max_rows (start, length) pairs; returns the
 * number of rows (at least 1, even for ""). */
size_t tui_wrap(const char *s, int width,
                size_t *starts, size_t *lens, size_t max_rows);
/* Byte offset where the longest suffix of s that fits width begins. */
size_t tui_tail_fit(const char *s, int width);

#endif /* CHAT_CLIENT_TUI_TEXT_H */

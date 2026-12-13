#define _XOPEN_SOURCE 700 /* wcwidth */

#include "tui_text.h"

#include <string.h>
#include <wchar.h>

/* Decodes the character at s (avail bytes left). Returns its byte length
 * (>= 1) and its display width in *w. Invalid or truncated sequences
 * count as one byte of width 1; control characters as width 0. */
static size_t next_char(const char *s, size_t avail, int *w) {
    mbstate_t st;
    memset(&st, 0, sizeof st);
    wchar_t wc;
    size_t n = mbrtowc(&wc, s, avail, &st);
    if (n == (size_t)-1 || n == (size_t)-2 || n == 0) {
        *w = 1;
        return 1;
    }
    int cw = wcwidth(wc);
    *w = cw < 0 ? 0 : cw;
    return n;
}

/* --- input line --- */

void tui_input_clear(TuiInput *in) {
    in->len = 0;
    in->buf[0] = '\0';
}

int tui_input_add(TuiInput *in, const char *utf8, size_t n) {
    if (in->len + n > TUI_INPUT_MAX) {
        return -1;
    }
    memcpy(in->buf + in->len, utf8, n);
    in->len += n;
    in->buf[in->len] = '\0';
    return 0;
}

void tui_input_backspace(TuiInput *in) {
    if (in->len == 0) {
        return;
    }
    /* step back over UTF-8 continuation bytes (10xxxxxx) to the lead */
    size_t i = in->len - 1;
    while (i > 0 && ((unsigned char)in->buf[i] & 0xC0) == 0x80) {
        --i;
    }
    in->len = i;
    in->buf[i] = '\0';
}

/* --- width and wrapping --- */

int tui_text_width(const char *s, size_t n) {
    int total = 0;
    size_t i = 0;
    while (i < n) {
        int w;
        i += next_char(s + i, n - i, &w);
        total += w;
    }
    return total;
}

size_t tui_wrap(const char *s, int width,
                size_t *starts, size_t *lens, size_t max_rows) {
    size_t n = strlen(s);
    size_t rows = 0;
    size_t row_start = 0;
    int row_w = 0;
    size_t i = 0;
    while (i < n) {
        int w;
        size_t b = next_char(s + i, n - i, &w);
        /* a character that does not fit starts a new row, unless the row
         * is empty (a wide char wider than the screen still needs one) */
        if (row_w + w > width && i > row_start) {
            if (rows < max_rows) {
                starts[rows] = row_start;
                lens[rows] = i - row_start;
            }
            rows++;
            row_start = i;
            row_w = 0;
        }
        row_w += w;
        i += b;
    }
    if (rows < max_rows) {
        starts[rows] = row_start;
        lens[rows] = n - row_start;
    }
    return rows + 1;
}

size_t tui_tail_fit(const char *s, int width) {
    size_t n = strlen(s);
    int total = tui_text_width(s, n);
    size_t off = 0;
    while (total > width && off < n) {
        int w;
        off += next_char(s + off, n - off, &w);
        total -= w;
    }
    return off;
}

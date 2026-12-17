#define _POSIX_C_SOURCE 200809L

#include "tui_text.h"

#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>

/* "中" is E4 B8 AD (3 bytes, width 2). */

static TuiInput g_in;

static void test_input_editing(void) {
    TuiInput *in = &g_in;
    tui_input_clear(in);
    assert(in->len == 0 && in->buf[0] == '\0');

    assert(tui_input_add(in, "a", 1) == 0);
    assert(tui_input_add(in, "中", 3) == 0);
    assert(tui_input_add(in, "b", 1) == 0);
    assert(in->len == 5 && strcmp(in->buf, "a中b") == 0);

    tui_input_backspace(in);
    assert(strcmp(in->buf, "a中") == 0);
    tui_input_backspace(in); /* removes all 3 bytes of 中 */
    assert(strcmp(in->buf, "a") == 0 && in->len == 1);
    tui_input_backspace(in);
    tui_input_backspace(in); /* empty: no-op */
    assert(in->len == 0 && in->buf[0] == '\0');
}

static void test_input_limit(void) {
    TuiInput *in = &g_in;
    tui_input_clear(in);
    for (int i = 0; i < TUI_INPUT_MAX - 1; ++i) {
        assert(tui_input_add(in, "x", 1) == 0);
    }
    assert(tui_input_add(in, "中", 3) == -1); /* 4095 + 3 > 4096 */
    assert(in->len == TUI_INPUT_MAX - 1);
    assert(tui_input_add(in, "y", 1) == 0);   /* exactly 4096 */
    assert(tui_input_add(in, "z", 1) == -1);
    assert(in->len == TUI_INPUT_MAX && in->buf[TUI_INPUT_MAX] == '\0');
}

static void test_width(void) {
    assert(tui_text_width("abc", 3) == 3);
    assert(tui_text_width("中文", 6) == 4);
    assert(tui_text_width("a中", 4) == 3);
    assert(tui_text_width("", 0) == 0);
    assert(tui_text_width("a\tb", 3) == 2);      /* control char: 0 */
    assert(tui_text_width("\xff" "a", 2) == 2);  /* invalid byte: 1 */
}

static void test_wrap(void) {
    size_t st[8], ln[8];
    assert(tui_wrap("abcdef", 4, st, ln, 8) == 2);
    assert(st[0] == 0 && ln[0] == 4 && st[1] == 4 && ln[1] == 2);

    /* "ab中cd" at width 3: "ab" (中 would need cols 3-4), "中c", "d" */
    assert(tui_wrap("ab中cd", 3, st, ln, 8) == 3);
    assert(st[0] == 0 && ln[0] == 2);
    assert(st[1] == 2 && ln[1] == 4);
    assert(st[2] == 6 && ln[2] == 1);

    assert(tui_wrap("", 10, st, ln, 8) == 1);
    assert(st[0] == 0 && ln[0] == 0);

    assert(tui_wrap("abc", 10, st, ln, 8) == 1 && ln[0] == 3);

    /* width 1 with a wide char: it still gets its own row */
    assert(tui_wrap("中a", 1, st, ln, 8) == 2);
    assert(ln[0] == 3 && ln[1] == 1);

    /* max_rows limits what is written, not the count */
    assert(tui_wrap("abcdef", 2, st, ln, 1) == 3);
    assert(st[0] == 0 && ln[0] == 2);
}

static void test_tail_fit(void) {
    assert(tui_tail_fit("abcdef", 3) == 3);     /* "def" */
    assert(tui_tail_fit("abc", 10) == 0);
    assert(tui_tail_fit("a中文", 4) == 1);      /* "中文" */
    assert(tui_tail_fit("a中文", 3) == 4);      /* "文" */
    assert(tui_tail_fit("", 5) == 0);
}

int main(void) {
    assert(setlocale(LC_CTYPE, "C.UTF-8") != NULL);
    test_input_editing();
    test_input_limit();
    test_width();
    test_wrap();
    test_tail_fit();
    printf("test_tui_text: all tests passed\n");
    return 0;
}

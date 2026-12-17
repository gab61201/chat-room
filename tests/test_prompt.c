#define _POSIX_C_SOURCE 200809L

#include "prompt.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Input comes from fmemopen, prompts and messages go to open_memstream. */

typedef struct {
    FILE *in;
    char *in_buf; /* backing store for fmemopen */
    FILE *err;
    char *err_buf;
    size_t err_len;
} Io;

static void io_open(Io *io, const char *input) {
    /* fmemopen needs a writable buffer the stream can point at */
    size_t n = strlen(input);
    char *copy = malloc(n + 1);
    assert(copy != NULL);
    memcpy(copy, input, n + 1);
    io->in_buf = copy;
    io->in = (n > 0) ? fmemopen(copy, n, "r") : fopen("/dev/null", "r");
    assert(io->in != NULL);
    io->err_buf = NULL;
    io->err_len = 0;
    io->err = open_memstream(&io->err_buf, &io->err_len);
    assert(io->err != NULL);
}

/* Returns what was written to err so far (NUL-terminated). */
static const char *io_err(Io *io) {
    fflush(io->err);
    return io->err_buf;
}

static void io_close(Io *io) {
    fclose(io->in);
    free(io->in_buf);
    fclose(io->err);
    free(io->err_buf);
}

static void test_reads_lf_crlf_and_last_line(void) {
    Io io;
    io_open(&io, "alice\nsecret\r\nAlice");
    char buf[65];

    assert(prompt_field(io.in, io.err, "Account", buf, 64, 0) == PROMPT_OK);
    assert(strcmp(buf, "alice") == 0);
    assert(strcmp(io_err(&io), "Account: ") == 0);

    assert(prompt_field(io.in, io.err, "Password", buf, 64, 1) == PROMPT_OK);
    assert(strcmp(buf, "secret") == 0); /* CRLF stripped; secret no-op */

    assert(prompt_field(io.in, io.err, "Username", buf, 64, 0) == PROMPT_OK);
    assert(strcmp(buf, "Alice") == 0); /* no trailing newline */
    assert(strcmp(io_err(&io), "Account: Password: Username: ") == 0);

    io_close(&io);
}

static void test_length_limit(void) {
    char input[2 * 70];
    memset(input, 'a', 8);
    input[8] = '\n';
    memset(input + 9, 'b', 9);
    input[18] = '\n';
    input[19] = '\0';

    Io io;
    io_open(&io, input);
    char buf[9];
    assert(prompt_field(io.in, io.err, "Account", buf, 8, 0) == PROMPT_OK);
    assert(strcmp(buf, "aaaaaaaa") == 0); /* exactly max */
    assert(prompt_field(io.in, io.err, "Account", buf, 8, 0) ==
           PROMPT_TOO_LONG);
    assert(strstr(io_err(&io), "Account is too long (max 8 bytes)\n") != NULL);
    io_close(&io);
}

static void test_overlong_line_is_drained(void) {
    /* longer than the internal line buffer, then a normal line */
    size_t big = PROMPT_LINE_CAP * 2;
    char *input = malloc(big + 16);
    assert(input != NULL);
    memset(input, 'x', big);
    strcpy(input + big, "\nnext\n");

    Io io;
    io_open(&io, input);
    char buf[65];
    assert(prompt_field(io.in, io.err, "Account", buf, 64, 0) ==
           PROMPT_TOO_LONG);
    assert(prompt_field(io.in, io.err, "Password", buf, 64, 0) == PROMPT_OK);
    assert(strcmp(buf, "next") == 0);
    io_close(&io);
    free(input);
}

static void test_empty_and_eof(void) {
    Io io;
    io_open(&io, "\r\n");
    char buf[65];
    assert(prompt_field(io.in, io.err, "Account", buf, 64, 0) == PROMPT_EMPTY);
    assert(strstr(io_err(&io), "Account cannot be empty\n") != NULL);
    assert(prompt_field(io.in, io.err, "Password", buf, 64, 1) == PROMPT_EOF);
    assert(strstr(io_err(&io), "Incomplete input: missing Password\n") != NULL);
    io_close(&io);

    io_open(&io, "");
    assert(prompt_field(io.in, io.err, "Account", buf, 64, 0) == PROMPT_EOF);
    io_close(&io);
}

static void test_invalid_args(void) {
    Io io;
    io_open(&io, "alice\n");
    char buf[PROMPT_LINE_CAP + 1];
    assert(prompt_field(NULL, io.err, "Account", buf, 64, 0) == PROMPT_EOF);
    assert(prompt_field(io.in, NULL, "Account", buf, 64, 0) == PROMPT_EOF);
    assert(prompt_field(io.in, io.err, NULL, buf, 64, 0) == PROMPT_EOF);
    assert(prompt_field(io.in, io.err, "Account", NULL, 64, 0) == PROMPT_EOF);
    assert(prompt_field(io.in, io.err, "Account", buf, PROMPT_LINE_CAP, 0) ==
           PROMPT_EOF);
    /* nothing was consumed by the rejected calls */
    assert(prompt_field(io.in, io.err, "Account", buf, 64, 0) == PROMPT_OK);
    assert(strcmp(buf, "alice") == 0);
    io_close(&io);
}

int main(void) {
    test_reads_lf_crlf_and_last_line();
    test_length_limit();
    test_overlong_line_is_drained();
    test_empty_and_eof();
    test_invalid_args();
    printf("test_prompt: all tests passed\n");
    return 0;
}

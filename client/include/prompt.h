#ifndef CHAT_CLIENT_PROMPT_H
#define CHAT_CLIENT_PROMPT_H

#include <stddef.h>
#include <stdio.h>

/* Interactive field input (docs/prompt.md): prompt, read one line,
 * optional echo-off for passwords, and the 1..max length check. */

#define PROMPT_LINE_CAP 512

typedef enum {
    PROMPT_OK       = 0,
    PROMPT_EOF      = -1,
    PROMPT_TOO_LONG = -2,
    PROMPT_EMPTY    = -3
} PromptResult;

/* Prints "<label>: " to err and reads one line from in into buf (at least
 * max + 1 bytes), stripping "\n" / "\r\n". secret: disable echo while
 * reading when in is a terminal. On failure the reason is printed to err
 * and buf is unspecified. Requires max < PROMPT_LINE_CAP. */
int prompt_field(FILE *in, FILE *err, const char *label,
                 char *buf, size_t max, int secret);

#endif /* CHAT_CLIENT_PROMPT_H */

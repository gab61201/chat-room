#define _POSIX_C_SOURCE 200809L

#include "prompt.h"

#include <signal.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define EXIT_INTERRUPT 130

/* --- echo-off for secret fields --- */

static struct termios g_saved_tio;
static int g_tty_fd = -1;
/* Set only while echo is off: the handler is installed a moment before
 * tcsetattr, and must not "restore" a terminal it never changed. */
static volatile sig_atomic_t g_echo_off = 0;

/* SIGINT while echo is off: restore the terminal, then leave.
 * Only async-signal-safe calls here. */
static void on_sigint(int sig) {
    (void)sig;
    if (g_echo_off) {
        tcsetattr(g_tty_fd, TCSANOW, &g_saved_tio);
        (void)!write(STDERR_FILENO, "\n", 1);
    }
    _exit(EXIT_INTERRUPT);
}

/* Returns 1 when echo was turned off (caller must echo_restore). */
static int echo_off(int fd, struct sigaction *old_sa) {
    if (!isatty(fd) || tcgetattr(fd, &g_saved_tio) != 0) {
        return 0;
    }
    g_tty_fd = fd;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, old_sa);

    struct termios t = g_saved_tio;
    t.c_lflag &= (tcflag_t)~ECHO;
    g_echo_off = 1;
    if (tcsetattr(fd, TCSANOW, &t) != 0) {
        g_echo_off = 0;
        sigaction(SIGINT, old_sa, NULL);
        return 0;
    }
    return 1;
}

static void echo_restore(FILE *err, const struct sigaction *old_sa) {
    tcsetattr(g_tty_fd, TCSANOW, &g_saved_tio);
    g_echo_off = 0;
    sigaction(SIGINT, old_sa, NULL);
    fputc('\n', err); /* the user's Enter was not echoed */
}

/* --- reading --- */

/* Reads one line into line (PROMPT_LINE_CAP bytes) without "\n"/"\r\n".
 * Returns PROMPT_OK, PROMPT_EOF, or PROMPT_TOO_LONG after draining the
 * rest of an over-long line. */
static int read_line(FILE *in, char *line) {
    if (fgets(line, PROMPT_LINE_CAP, in) == NULL) {
        return PROMPT_EOF;
    }
    size_t n = strlen(line);
    int rc = PROMPT_OK;
    if (n > 0 && line[n - 1] == '\n') {
        line[--n] = '\0';
    } else if (!feof(in)) {
        int ch;
        while ((ch = fgetc(in)) != EOF && ch != '\n') {
        }
        rc = PROMPT_TOO_LONG;
    }
    if (n > 0 && line[n - 1] == '\r') {
        line[--n] = '\0';
    }
    return rc;
}

int prompt_field(FILE *in, FILE *err, const char *label,
                 char *buf, size_t max, int secret) {
    if (in == NULL || err == NULL || label == NULL || buf == NULL ||
        max >= PROMPT_LINE_CAP) {
        return PROMPT_EOF;
    }

    /* Echo goes off before the label appears, so nothing typed after
     * seeing the label can be echoed. */
    struct sigaction old_sa;
    int hidden = secret && echo_off(fileno(in), &old_sa);
    fprintf(err, "%s: ", label);
    fflush(err);

    char line[PROMPT_LINE_CAP];
    int rc = read_line(in, line);
    if (hidden) {
        echo_restore(err, &old_sa);
    }

    size_t n = (rc == PROMPT_EOF) ? 0 : strlen(line);
    if (rc == PROMPT_OK && n > max) {
        rc = PROMPT_TOO_LONG;
    } else if (rc == PROMPT_OK && n == 0) {
        rc = PROMPT_EMPTY;
    }

    switch (rc) {
    case PROMPT_EOF:
        fprintf(err, "Incomplete input: missing %s\n", label);
        break;
    case PROMPT_TOO_LONG:
        fprintf(err, "%s is too long (max %zu bytes)\n", label, max);
        break;
    case PROMPT_EMPTY:
        fprintf(err, "%s cannot be empty\n", label);
        break;
    default:
        memcpy(buf, line, n + 1);
        break;
    }
    return rc;
}

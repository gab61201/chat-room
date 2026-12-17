#define _POSIX_C_SOURCE 200809L

#include "log.h"

#include <ctype.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

#define LOG_MSG_MAX 512

static FILE     *log_stream    = NULL;
static LogLevel log_min_level = LOG_INFO;

static int level_valid(LogLevel level) {
    return level >= LOG_DEBUG && level <= LOG_ERROR;
}

int log_init(FILE *stream, LogLevel min_level) {
    if (!level_valid(min_level)) {
        return -1;
    }
    log_stream    = stream ? stream : stderr;
    log_min_level = min_level;
    return 0;
}

int log_set_level(LogLevel min_level) {
    if (!level_valid(min_level)) {
        return -1;
    }
    log_min_level = min_level;
    return 0;
}

static int eq_nocase(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

int log_parse_level(const char *name, LogLevel *out) {
    if (name == NULL || out == NULL) {
        return -1;
    }
    if (eq_nocase(name, "debug")) {
        *out = LOG_DEBUG;
        return 0;
    }
    if (eq_nocase(name, "info")) {
        *out = LOG_INFO;
        return 0;
    }
    if (eq_nocase(name, "warn")) {
        *out = LOG_WARN;
        return 0;
    }
    if (eq_nocase(name, "error")) {
        *out = LOG_ERROR;
        return 0;
    }
    return -1;
}

int log_debug_compiled(void) {
#if LOG_COMPILE_DEBUG
    return 1;
#else
    return 0;
#endif
}

void log_msg(LogLevel level, const char *fmt, ...) {
    if (!log_stream || fmt == NULL || !level_valid(level)) {
        return;
    }
#if !LOG_COMPILE_DEBUG
    if (level == LOG_DEBUG) {
        return;
    }
#endif
    if (level < log_min_level) {
        return;
    }

    static const char *tags[] = {"DEBUG", "INFO ", "WARN ", "ERROR"};

    /* Format the whole line into one buffer, then a single fprintf so the
     * output stays atomic per line (glibc stdio locking covers concurrency). */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm_utc;
    gmtime_r(&ts.tv_sec, &tm_utc);

    char timestamp[24]; /* "YYYY-MM-DD HH:MM:SS" + NUL */
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm_utc);

    char msg[LOG_MSG_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    fprintf(log_stream, "%s [%s] %s\n", timestamp, tags[level], msg);
}
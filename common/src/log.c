#define _POSIX_C_SOURCE 200809L

#include "log.h"

#include <stdarg.h>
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

void log_msg(LogLevel level, const char *fmt, ...) {
    if (!log_stream || fmt == NULL || !level_valid(level)) {
        return;
    }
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
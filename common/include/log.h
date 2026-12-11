#ifndef CHAT_LOG_H
#define CHAT_LOG_H

#include <stdio.h>

typedef enum {
    LOG_DEBUG = 0,
    LOG_INFO  = 1,
    LOG_WARN  = 2,
    LOG_ERROR = 3
} LogLevel;

/* Sets the output stream and minimum level. stream == NULL means stderr.
 * Returns 0 on success, -1 on invalid min_level. */
int log_init(FILE *stream, LogLevel min_level);

/* Changes the minimum level at runtime.
 * Returns 0 on success, -1 on invalid min_level. */
int log_set_level(LogLevel min_level);

/* Logs one line if level >= min_level. Messages below the minimum level,
 * a NULL fmt, or an out-of-range level are silently ignored.
 * Thread-safety relies on a single fprintf call (stdio internal locking). */
void log_msg(LogLevel level, const char *fmt, ...);

#endif /* CHAT_LOG_H */
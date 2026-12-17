#ifndef CHAT_LOG_H
#define CHAT_LOG_H

#include <stdio.h>

#ifndef LOG_COMPILE_DEBUG
#define LOG_COMPILE_DEBUG 1
#endif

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

/* Parses a case-insensitive level name ("debug", "info", "warn", "error").
 * Returns 0 and writes *out on success, -1 on invalid input. */
int log_parse_level(const char *name, LogLevel *out);

/* Returns 1 if debug logs were compiled in (LOG_COMPILE_DEBUG != 0), else 0. */
int log_debug_compiled(void);

/* Logs one line if level >= min_level (and debug is compiled in for LOG_DEBUG).
 * Messages below the minimum level, a NULL fmt, or an out-of-range level are
 * silently ignored. Thread-safety relies on a single fprintf call. */
void log_msg(LogLevel level, const char *fmt, ...);

/* Compile-time gated debug log macro: expands to a no-op with zero argument
 * evaluation when LOG_COMPILE_DEBUG == 0. */
#if LOG_COMPILE_DEBUG
#define LOG_DEBUG_MSG(...) log_msg(LOG_DEBUG, __VA_ARGS__)
#else
#define LOG_DEBUG_MSG(...) ((void)0)
#endif

#endif /* CHAT_LOG_H */
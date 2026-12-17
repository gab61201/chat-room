#ifndef CHAT_BENCH_CONFIG_H
#define CHAT_BENCH_CONFIG_H

#include <stdint.h>
#include <stdio.h>

#define BENCH_DEFAULT_HOST       "127.0.0.1"
#define BENCH_DEFAULT_PORT       8888U
#define BENCH_DEFAULT_CLIENTS    100
#define BENCH_DEFAULT_MSGS       10
#define BENCH_DEFAULT_TIMEOUT_MS 10000

#define BENCH_MAX_CLIENTS        1000
#define BENCH_MAX_MSGS           10000
#define BENCH_MIN_TIMEOUT_MS     100
#define BENCH_MAX_TIMEOUT_MS     60000

typedef struct {
    const char *host;
    uint16_t port;
    int n_clients;
    int msgs_per_client;
    int timeout_ms;
} BenchConfig;

/* Parses CLI flags into *out.
 * Returns 0 on success, 1 if --help was requested, or -1 on invalid args. */
int bench_parse_args(int argc, char **argv, BenchConfig *out);

/* Writes CLI usage text to fp. */
void bench_print_usage(FILE *fp, const char *prog);

#endif /* CHAT_BENCH_CONFIG_H */

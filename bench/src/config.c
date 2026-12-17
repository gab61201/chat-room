#include "bench_config.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int parse_ulong(const char *s, unsigned long *out) {
    if (s == NULL || s[0] == '\0' || s[0] == '-') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return -1;
    }
    *out = v;
    return 0;
}

int bench_parse_args(int argc, char **argv, BenchConfig *out) {
    if (argc < 1 || argv == NULL || out == NULL) {
        return -1;
    }

    out->host = BENCH_DEFAULT_HOST;
    out->port = BENCH_DEFAULT_PORT;
    out->n_clients = BENCH_DEFAULT_CLIENTS;
    out->msgs_per_client = BENCH_DEFAULT_MSGS;
    out->timeout_ms = BENCH_DEFAULT_TIMEOUT_MS;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0) {
            return 1;
        }
        if (strcmp(arg, "-h") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                return -1;
            }
            out->host = argv[++i];
        } else if (strcmp(arg, "-p") == 0) {
            unsigned long v = 0;
            if (i + 1 >= argc || parse_ulong(argv[++i], &v) != 0 ||
                v < 1 || v > 65535) {
                return -1;
            }
            out->port = (uint16_t)v;
        } else if (strcmp(arg, "-n") == 0) {
            unsigned long v = 0;
            if (i + 1 >= argc || parse_ulong(argv[++i], &v) != 0 ||
                v < 1 || v > (unsigned long)BENCH_MAX_CLIENTS) {
                return -1;
            }
            out->n_clients = (int)v;
        } else if (strcmp(arg, "-m") == 0) {
            unsigned long v = 0;
            if (i + 1 >= argc || parse_ulong(argv[++i], &v) != 0 ||
                v < 1 || v > (unsigned long)BENCH_MAX_MSGS) {
                return -1;
            }
            out->msgs_per_client = (int)v;
        } else if (strcmp(arg, "-t") == 0) {
            unsigned long v = 0;
            if (i + 1 >= argc || parse_ulong(argv[++i], &v) != 0 ||
                v < (unsigned long)BENCH_MIN_TIMEOUT_MS ||
                v > (unsigned long)BENCH_MAX_TIMEOUT_MS) {
                return -1;
            }
            out->timeout_ms = (int)v;
        } else {
            return -1;
        }
    }
    return 0;
}

void bench_print_usage(FILE *fp, const char *prog) {
    if (fp == NULL) {
        return;
    }
    fprintf(fp,
            "用法：%s [-h host] [-p port] [-n clients] [-m msgs] [-t timeout_ms]\n"
            "\n"
            "  -h host        伺服器位址（預設 %s）\n"
            "  -p port        伺服器埠（1–65535，預設 %u）\n"
            "  -n clients     併發 client 執行緒數（1–%d，預設 %d）\n"
            "  -m msgs        每條連線發送的訊息數（1–%d，預設 %d）\n"
            "  -t timeout_ms  單次收發逾時毫秒（%d–%d，預設 %d）\n"
            "  --help         顯示此說明\n",
            prog != NULL ? prog : "chat-bench",
            BENCH_DEFAULT_HOST, BENCH_DEFAULT_PORT,
            BENCH_MAX_CLIENTS, BENCH_DEFAULT_CLIENTS,
            BENCH_MAX_MSGS, BENCH_DEFAULT_MSGS,
            BENCH_MIN_TIMEOUT_MS, BENCH_MAX_TIMEOUT_MS,
            BENCH_DEFAULT_TIMEOUT_MS);
}

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "server_main.h"

#include "master.h"

#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_HOST "0.0.0.0"
#define DEFAULT_PORT 8888

static void usage(const char *prog) {
    fprintf(stderr,
            "用法：%s [-h host] [-p port] [-w workers] [-c cap] [-d] [--log-level level]\n"
            "\n"
            "  -h host            監聽位址（IPv4 點分字串，預設 %s）\n"
            "  -p port            監聽埠（1–65535，預設 %d）\n"
            "  -w workers         Worker 數（>0 指定；預設 0 = CPU 核心數）\n"
            "  -c cap             每 Worker 連線上限（>0 指定；預設 0 = 自動）\n"
            "  -d                 開啟執行期 debug 日誌（等同 --log-level debug）\n"
            "  --log-level level  執行期日誌等級：debug|info|warn|error（預設 info）\n",
            prog, DEFAULT_HOST, DEFAULT_PORT);
}

/* Parses one option's value. Returns 0 on success, -1 on missing value
 * or bad number (caller prints usage and exits 2). */
static int parse_uint(const char *s, unsigned long *out) {
    if (s == NULL) {
        return -1;
    }
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || *end != '\0') {
        return -1;
    }
    *out = v;
    return 0;
}

int chat_server_main(int argc, char **argv) {
    LogLevel log_level = LOG_INFO;
    const char *env_level = getenv("CHAT_LOG_LEVEL");
    if (env_level != NULL && *env_level != '\0') {
        LogLevel parsed;
        if (log_parse_level(env_level, &parsed) == 0) {
            log_level = parsed;
        }
    }

    const char *host = DEFAULT_HOST;
    unsigned long port = DEFAULT_PORT;
    unsigned long workers = 0;
    unsigned long cap = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(arg, "-p") == 0 && i + 1 < argc) {
            if (parse_uint(argv[++i], &port) != 0 || port == 0 ||
                port > 65535) {
                usage(argv[0]);
                return 2;
            }
        } else if (strcmp(arg, "-w") == 0 && i + 1 < argc) {
            if (parse_uint(argv[++i], &workers) != 0) {
                usage(argv[0]);
                return 2;
            }
        } else if (strcmp(arg, "-c") == 0 && i + 1 < argc) {
            if (parse_uint(argv[++i], &cap) != 0) {
                usage(argv[0]);
                return 2;
            }
        } else if (strcmp(arg, "-d") == 0) {
            log_level = LOG_DEBUG;
        } else if (strcmp(arg, "--log-level") == 0 && i + 1 < argc) {
            if (log_parse_level(argv[++i], &log_level) != 0) {
                usage(argv[0]);
                return 2;
            }
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    log_init(stderr, log_level);
    LOG_DEBUG_MSG("chat-server: runtime debug enabled (compile-time=%d, host=%s, port=%lu)",
                  log_debug_compiled(), host, port);

    Master m;
    int rc = master_start(host, (uint16_t)port, (int)workers, (int)cap, &m);
    if (rc != 0) {
        log_msg(LOG_ERROR, "chat-server: master_start failed (rc=%d)", rc);
        return 1;
    }
    log_msg(LOG_INFO, "chat-server: listening on %s:%lu with %d worker(s)",
            host, port, m.n_workers);

    rc = master_run(&m);
    master_stop(&m); /* idempotent: reaps workers, releases shm and fds */

    if (rc != 0) {
        log_msg(LOG_ERROR, "chat-server: fatal runtime error (rc=%d)", rc);
        return 1;
    }
    log_msg(LOG_INFO, "chat-server: graceful shutdown");
    return 0;
}

int main(int argc, char **argv) {
    return chat_server_main(argc, argv);
}
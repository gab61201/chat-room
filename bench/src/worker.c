#define _POSIX_C_SOURCE 200809L

#include "bench_worker.h"

#include "chat.h"
#include "conn.h"
#include "link.h"
#include "protocol.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define BENCH_STATUS_ACCOUNT_EXISTS 2
#define BENCH_CTRL_ACCOUNT          "bench_ctrl"
#define BENCH_DEFAULT_PASS          "bench_pass"

static double now_ms_double(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void on_push_count(void *ctx, uint16_t opcode,
                          const uint8_t *payload, uint32_t len) {
    (void)payload;
    (void)len;
    if (opcode == OP_MSG_PUSH && ctx != NULL) {
        BenchWorkerArg *w = (BenchWorkerArg *)ctx;
        w->push_count++;
    }
}

int bench_setup_room(const char *host, uint16_t port, int timeout_ms,
                     const char *room_name, uint32_t *out_room_id) {
    if (host == NULL || room_name == NULL || out_room_id == NULL) {
        return -1;
    }

    CliConn conn;
    if (cli_connect(&conn, host, port, timeout_ms) != CLI_OK) {
        return -1;
    }

    uint32_t uid = 0;
    int st = cli_register(&conn, BENCH_CTRL_ACCOUNT, BENCH_DEFAULT_PASS,
                          "BenchCtrl", &uid);
    if (st != 0 && st != BENCH_STATUS_ACCOUNT_EXISTS) {
        cli_close(&conn);
        return -1;
    }

    char uname[CLI_USERNAME_MAX + 1];
    st = cli_login(&conn, BENCH_CTRL_ACCOUNT, BENCH_DEFAULT_PASS,
                   &uid, uname, sizeof uname);
    if (st != 0) {
        cli_close(&conn);
        return -1;
    }

    CliLink link;
    CliLinkHandlers h = {0};
    if (cli_link_start(&link, &conn, &h, 0) != CLI_OK) {
        cli_logout(&conn);
        return -1;
    }

    uint32_t rid = 0;
    st = cli_room_create(&link, room_name, 0, "", &rid);
    cli_link_stop(&link);
    cli_logout(&conn);

    if (st != 0) {
        return -1;
    }
    *out_room_id = rid;
    return 0;
}

void *bench_worker_run(void *arg) {
    BenchWorkerArg *w = (BenchWorkerArg *)arg;
    if (w == NULL) {
        return NULL;
    }

    w->ok_count = 0;
    w->err_count = 0;
    w->push_count = 0;
    w->setup_err = 0;

    CliConn conn;
    CliLink link;
    int connected = 0;
    int link_started = 0;

    char account[64];
    char username[64];
    snprintf(account, sizeof account, "bench_u_%d", w->id);
    snprintf(username, sizeof username, "BenchUser_%d", w->id);

    if (cli_connect(&conn, w->host, w->port, w->timeout_ms) != CLI_OK) {
        w->setup_err = 1;
    } else {
        connected = 1;
    }

    if (w->setup_err == 0) {
        uint32_t uid = 0;
        int st = cli_register(&conn, account, BENCH_DEFAULT_PASS,
                              username, &uid);
        if (st != 0 && st != BENCH_STATUS_ACCOUNT_EXISTS) {
            w->setup_err = 2;
        }
    }

    if (w->setup_err == 0) {
        uint32_t uid = 0;
        char uname[CLI_USERNAME_MAX + 1];
        int st = cli_login(&conn, account, BENCH_DEFAULT_PASS,
                           &uid, uname, sizeof uname);
        if (st != 0) {
            w->setup_err = 3;
        }
    }

    if (w->setup_err == 0) {
        CliLinkHandlers h = {
            .on_push = on_push_count,
            .on_disconnect = NULL,
            .ctx = w,
        };
        if (cli_link_start(&link, &conn, &h, 0) != CLI_OK) {
            w->setup_err = 4;
        } else {
            link_started = 1;
        }
    }

    if (w->setup_err == 0) {
        uint32_t members = 0;
        int st = cli_room_join(&link, w->room_id, "", &members);
        if (st != 0) {
            w->setup_err = 5;
        }
    }

    if (w->setup_err != 0) {
        if (link_started) {
            cli_link_stop(&link);
            link_started = 0;
        }
        if (connected) {
            cli_close(&conn);
            connected = 0;
        }
    }

    if (w->barrier_online != NULL) {
        pthread_barrier_wait(w->barrier_online);
    }
    if (w->barrier_start != NULL) {
        pthread_barrier_wait(w->barrier_start);
    }

    if (w->setup_err == 0) {
        char msg[128];
        for (int i = 0; i < w->msgs_per_client; i++) {
            snprintf(msg, sizeof msg, "bench client=%d msg=%d", w->id, i);
            uint64_t ts_ms = 0;
            double t0 = now_ms_double();
            int st = cli_msg_send(&link, w->room_id, msg, &ts_ms);
            double rtt_ms = now_ms_double() - t0;
            if (st == 0) {
                if (w->samples_ms != NULL) {
                    w->samples_ms[w->ok_count] = rtt_ms;
                }
                w->ok_count++;
            } else {
                w->err_count++;
            }
        }
    }

    if (w->barrier_done != NULL) {
        pthread_barrier_wait(w->barrier_done);
    }

    if (link_started) {
        cli_link_stop(&link);
    }
    if (connected) {
        cli_logout(&conn);
    }
    return NULL;
}

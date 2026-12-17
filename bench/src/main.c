#define _POSIX_C_SOURCE 200809L

#include "bench_stats.h"
#include "log.h"
#include "net.h"
#include "payload.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_HOST       "127.0.0.1"
#define DEFAULT_PORT       8888
#define DEFAULT_CLIENTS    20
#define DEFAULT_MSGS       10
#define DEFAULT_TIMEOUT_MS 10000
#define MAX_CLIENTS        1000
#define MAX_MSGS           10000

typedef struct {
    const char *host;
    uint16_t port;
    int n_clients;
    int n_msgs;
    int timeout_ms;
    LogLevel log_level;
} BenchOpts;

typedef struct {
    const BenchOpts *opts;
    uint32_t room_id;
    long run_id;

    pthread_barrier_t barrier_online;
    pthread_barrier_t barrier_start;
    pthread_barrier_t barrier_done;

    uint32_t proof_online_users;
    uint32_t proof_total_rooms;
    uint64_t proof_total_requests;
    int proof_ok;

    struct timespec t_start;
    struct timespec t_end;
} BenchShared;

typedef struct {
    int id;
    BenchShared *shared;

    int connected;
    int setup_ok;
    double *latencies_ms;
    size_t ok_count;
    size_t err_count;
    size_t push_count;
} WorkerArg;

static double diff_ms(const struct timespec *a, const struct timespec *b) {
    double s = (double)(b->tv_sec - a->tv_sec);
    double ns = (double)(b->tv_nsec - a->tv_nsec);
    return s * 1000.0 + ns / 1e6;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "用法：%s [-h host] [-p port] [-n clients] [-m msgs] [-t timeout_ms] [-d]\n"
            "\n"
            "  -h host        伺服器位址（預設 %s）\n"
            "  -p port        伺服器埠（1–65535，預設 %d）\n"
            "  -n clients     併發 client 數（1–%d，預設 %d）\n"
            "  -m msgs        每個 client 發送訊息數（1–%d，預設 %d）\n"
            "  -t timeout_ms  單次收發逾時毫秒（預設 %d）\n"
            "  -d             開啟 debug 日誌\n",
            prog, DEFAULT_HOST, DEFAULT_PORT, MAX_CLIENTS, DEFAULT_CLIENTS,
            MAX_MSGS, DEFAULT_MSGS, DEFAULT_TIMEOUT_MS);
}

static int parse_u32(const char *s, unsigned long *out) {
    if (s == NULL || *s == '\0') {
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

static int parse_args(int argc, char **argv, BenchOpts *o) {
    o->host = DEFAULT_HOST;
    o->port = DEFAULT_PORT;
    o->n_clients = DEFAULT_CLIENTS;
    o->n_msgs = DEFAULT_MSGS;
    o->timeout_ms = DEFAULT_TIMEOUT_MS;
    o->log_level = LOG_WARN;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        unsigned long v = 0;
        if (strcmp(a, "-h") == 0 && i + 1 < argc) {
            o->host = argv[++i];
        } else if (strcmp(a, "-p") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &v) != 0 || v < 1 || v > 65535) {
                return -1;
            }
            o->port = (uint16_t)v;
        } else if (strcmp(a, "-n") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &v) != 0 || v < 1 || v > MAX_CLIENTS) {
                return -1;
            }
            o->n_clients = (int)v;
        } else if (strcmp(a, "-m") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &v) != 0 || v < 1 || v > MAX_MSGS) {
                return -1;
            }
            o->n_msgs = (int)v;
        } else if (strcmp(a, "-t") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &v) != 0 || v < 100 || v > 120000) {
                return -1;
            }
            o->timeout_ms = (int)v;
        } else if (strcmp(a, "-d") == 0) {
            o->log_level = LOG_DEBUG;
        } else {
            return -1;
        }
    }
    return 0;
}

static int tcp_connect(const char *host, uint16_t port, int timeout_ms) {
    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, pstr, &hints, &res) != 0) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *it = res; it != NULL; it = it->ai_next) {
        int s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s < 0) {
            continue;
        }
        if (net_set_timeout(s, timeout_ms, timeout_ms) != 0) {
            close(s);
            continue;
        }
        if (connect(s, it->ai_addr, it->ai_addrlen) == 0) {
            fd = s;
            break;
        }
        close(s);
    }
    freeaddrinfo(res);
    return fd;
}

/* Reads packets until expected_op (with matching seq if expected_seq != 0) arrives.
 * Automatically answers OP_PING with OP_PONG and counts OP_MSG_PUSH frames.
 * Returns payload length (>= 0) on success, -1 on error. */
static int recv_expected(int fd, uint16_t expected_op, uint16_t expected_seq,
                         uint8_t *buf, size_t cap, size_t *push_count) {
    PacketHeader hdr;
    for (;;) {
        int n = net_recv_packet(fd, &hdr, buf, cap);
        if (n < 0) {
            return -1;
        }
        if (hdr.opcode == OP_PING) {
            if (net_send_packet(fd, OP_PONG, 0, NULL, 0) != 0) {
                return -1;
            }
            continue;
        }
        if (hdr.opcode == OP_MSG_PUSH) {
            if (push_count != NULL) {
                (*push_count)++;
            }
            continue;
        }
        if (hdr.opcode == OP_ERROR_RESP) {
            return -1;
        }
        if (hdr.opcode == expected_op &&
            (expected_seq == 0 || hdr.seq == expected_seq)) {
            return n;
        }
        return -1;
    }
}

static int do_register(int fd, uint16_t *seq, const char *account,
                       const char *password, const char *username) {
    uint8_t req[512];
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    if (pl_put_str(&w, account, strlen(account)) != PL_OK ||
        pl_put_str(&w, password, strlen(password)) != PL_OK ||
        pl_put_str(&w, username, strlen(username)) != PL_OK) {
        return -1;
    }
    uint16_t s = ++(*seq);
    if (net_send_packet(fd, OP_REGISTER_REQ, s, req, (uint32_t)w.len) != 0) {
        return -1;
    }
    uint8_t resp[256];
    int n = recv_expected(fd, OP_REGISTER_RESP, s, resp, sizeof(resp), NULL);
    if (n < 2) {
        return -1;
    }
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    uint16_t status = 0;
    if (pl_get_u16(&r, &status) != PL_OK) {
        return -1;
    }
    return (status == 0) ? 0 : -1;
}

static int do_login(int fd, uint16_t *seq, const char *account,
                    const char *password) {
    uint8_t req[512];
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    if (pl_put_str(&w, account, strlen(account)) != PL_OK ||
        pl_put_str(&w, password, strlen(password)) != PL_OK) {
        return -1;
    }
    uint16_t s = ++(*seq);
    if (net_send_packet(fd, OP_LOGIN_REQ, s, req, (uint32_t)w.len) != 0) {
        return -1;
    }
    uint8_t resp[256];
    int n = recv_expected(fd, OP_LOGIN_RESP, s, resp, sizeof(resp), NULL);
    if (n < 2) {
        return -1;
    }
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    uint16_t status = 0;
    if (pl_get_u16(&r, &status) != PL_OK) {
        return -1;
    }
    return (status == 0) ? 0 : -1;
}

static int do_create_room(int fd, uint16_t *seq, const char *room_name,
                          uint32_t *out_room_id) {
    uint8_t req[256];
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    if (pl_put_str(&w, room_name, strlen(room_name)) != PL_OK ||
        pl_put_u8(&w, 0) != PL_OK ||
        pl_put_str(&w, "", 0) != PL_OK) {
        return -1;
    }
    uint16_t s = ++(*seq);
    if (net_send_packet(fd, OP_ROOM_CREATE_REQ, s, req, (uint32_t)w.len) != 0) {
        return -1;
    }
    uint8_t resp[256];
    int n = recv_expected(fd, OP_ROOM_CREATE_RESP, s, resp, sizeof(resp), NULL);
    if (n < 6) {
        return -1;
    }
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    uint16_t status = 0;
    uint32_t rid = 0;
    if (pl_get_u16(&r, &status) != PL_OK || pl_get_u32(&r, &rid) != PL_OK) {
        return -1;
    }
    if (status != 0) {
        return -1;
    }
    *out_room_id = rid;
    return 0;
}

static int do_join_room(int fd, uint16_t *seq, uint32_t room_id) {
    uint8_t req[64];
    PlWriter w;
    pl_writer_init(&w, req, sizeof(req));
    if (pl_put_u32(&w, room_id) != PL_OK || pl_put_str(&w, "", 0) != PL_OK) {
        return -1;
    }
    uint16_t s = ++(*seq);
    if (net_send_packet(fd, OP_ROOM_JOIN_REQ, s, req, (uint32_t)w.len) != 0) {
        return -1;
    }
    uint8_t resp[256];
    int n = recv_expected(fd, OP_ROOM_JOIN_RESP, s, resp, sizeof(resp), NULL);
    if (n < 2) {
        return -1;
    }
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    uint16_t status = 0;
    if (pl_get_u16(&r, &status) != PL_OK) {
        return -1;
    }
    return (status == 0) ? 0 : -1;
}

static int do_server_info(int fd, uint16_t *seq, uint32_t *online,
                          uint32_t *rooms, uint64_t *requests,
                          size_t *push_count) {
    uint16_t s = ++(*seq);
    if (net_send_packet(fd, OP_SERVER_INFO_REQ, s, NULL, 0) != 0) {
        return -1;
    }
    uint8_t resp[256];
    int n = recv_expected(fd, OP_SERVER_INFO_RESP, s, resp, sizeof(resp),
                          push_count);
    if (n < 16) {
        return -1;
    }
    PlReader r;
    pl_reader_init(&r, resp, (size_t)n);
    if (pl_get_u32(&r, online) != PL_OK ||
        pl_get_u32(&r, rooms) != PL_OK ||
        pl_get_u64(&r, requests) != PL_OK) {
        return -1;
    }
    return 0;
}

static int prepare_room(const BenchOpts *opts, long run_id, uint32_t *room_id) {
    int fd = tcp_connect(opts->host, opts->port, opts->timeout_ms);
    if (fd < 0) {
        log_msg(LOG_ERROR, "bench: failed to connect to %s:%u",
                opts->host, (unsigned)opts->port);
        return -1;
    }
    uint16_t seq = 0;
    char acc[64];
    char rname[64];
    snprintf(acc, sizeof(acc), "bench_ctrl_%ld", run_id);
    snprintf(rname, sizeof(rname), "bench_room_%ld", run_id);

    int ok = 0;
    if (do_register(fd, &seq, acc, "benchpass123", "BenchCtrl") != 0) {
        log_msg(LOG_ERROR, "bench: control register failed");
        ok = -1;
    } else if (do_login(fd, &seq, acc, "benchpass123") != 0) {
        log_msg(LOG_ERROR, "bench: control login failed");
        ok = -1;
    } else if (do_create_room(fd, &seq, rname, room_id) != 0) {
        log_msg(LOG_ERROR, "bench: create room failed");
        ok = -1;
    } else {
        (void)net_send_packet(fd, OP_LOGOUT, ++seq, NULL, 0);
    }
    close(fd);
    return ok;
}

static void *worker_thread(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    BenchShared *sh = wa->shared;
    const BenchOpts *opts = sh->opts;

    int fd = tcp_connect(opts->host, opts->port, opts->timeout_ms);
    uint16_t seq = 0;
    if (fd >= 0) {
        wa->connected = 1;
        char acc[64];
        char uname[64];
        snprintf(acc, sizeof(acc), "bench_%ld_%d", sh->run_id, wa->id);
        snprintf(uname, sizeof(uname), "User%d", wa->id);

        if (do_register(fd, &seq, acc, "benchpass123", uname) == 0 &&
            do_login(fd, &seq, acc, "benchpass123") == 0 &&
            do_join_room(fd, &seq, sh->room_id) == 0) {
            wa->setup_ok = 1;
            LOG_DEBUG_MSG("bench worker %d: online and joined room %u",
                          wa->id, (unsigned)sh->room_id);
        } else {
            log_msg(LOG_WARN, "bench worker %d: setup failed", wa->id);
        }
    } else {
        log_msg(LOG_WARN, "bench worker %d: connect failed", wa->id);
    }

    /* Phase 1: all N clients are now online concurrently. */
    pthread_barrier_wait(&sh->barrier_online);

    if (wa->id == 0 && wa->setup_ok) {
        if (do_server_info(fd, &seq, &sh->proof_online_users,
                           &sh->proof_total_rooms, &sh->proof_total_requests,
                           &wa->push_count) == 0) {
            sh->proof_ok = 1;
        }
    }

    /* Phase 2: synchronized start of message stress burst. */
    int brc = pthread_barrier_wait(&sh->barrier_start);
    if (brc == PTHREAD_BARRIER_SERIAL_THREAD) {
        clock_gettime(CLOCK_MONOTONIC, &sh->t_start);
    }

    if (wa->setup_ok) {
        uint8_t req[256];
        uint8_t resp[4608];
        for (int i = 0; i < opts->n_msgs; i++) {
            char body[64];
            snprintf(body, sizeof(body), "bench w=%d m=%d", wa->id, i);

            PlWriter w;
            pl_writer_init(&w, req, sizeof(req));
            if (pl_put_u32(&w, sh->room_id) != PL_OK ||
                pl_put_str(&w, body, strlen(body)) != PL_OK) {
                wa->err_count++;
                continue;
            }

            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            uint16_t s = ++seq;
            if (net_send_packet(fd, OP_MSG_SEND, s, req, (uint32_t)w.len) != 0) {
                wa->err_count++;
                continue;
            }
            int n = recv_expected(fd, OP_MSG_ACK, s, resp, sizeof(resp),
                                  &wa->push_count);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (n < 2) {
                wa->err_count++;
                continue;
            }
            PlReader r;
            pl_reader_init(&r, resp, (size_t)n);
            uint16_t status = 0;
            if (pl_get_u16(&r, &status) != PL_OK || status != 0) {
                wa->err_count++;
                continue;
            }
            wa->latencies_ms[wa->ok_count++] = diff_ms(&t0, &t1);
        }
    } else {
        wa->err_count += (size_t)opts->n_msgs;
    }

    /* Phase 3: hold all connections until every client finishes sending. */
    brc = pthread_barrier_wait(&sh->barrier_done);
    if (brc == PTHREAD_BARRIER_SERIAL_THREAD) {
        clock_gettime(CLOCK_MONOTONIC, &sh->t_end);
    }

    if (fd >= 0) {
        if (wa->setup_ok) {
            (void)net_send_packet(fd, OP_LOGOUT, ++seq, NULL, 0);
        }
        close(fd);
    }
    return NULL;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    BenchOpts opts;
    if (parse_args(argc, argv, &opts) != 0) {
        usage(argc > 0 ? argv[0] : "chat-bench");
        return 2;
    }
    log_init(stderr, opts.log_level);

    long run_id = (long)getpid() * 1000L + (long)(time(NULL) % 1000);
    BenchShared shared;
    memset(&shared, 0, sizeof(shared));
    shared.opts = &opts;
    shared.run_id = run_id;

    if (prepare_room(&opts, run_id, &shared.room_id) != 0) {
        fprintf(stderr, "chat-bench: failed to prepare room on %s:%u\n",
                opts.host, (unsigned)opts.port);
        return 1;
    }

    pthread_barrier_init(&shared.barrier_online, NULL, (unsigned)opts.n_clients);
    pthread_barrier_init(&shared.barrier_start, NULL, (unsigned)opts.n_clients);
    pthread_barrier_init(&shared.barrier_done, NULL, (unsigned)opts.n_clients);

    pthread_t *threads = calloc((size_t)opts.n_clients, sizeof(pthread_t));
    WorkerArg *args = calloc((size_t)opts.n_clients, sizeof(WorkerArg));
    double *all_lat = calloc((size_t)opts.n_clients * (size_t)opts.n_msgs,
                             sizeof(double));
    if (!threads || !args || !all_lat) {
        fprintf(stderr, "chat-bench: out of memory\n");
        free(threads);
        free(args);
        free(all_lat);
        return 1;
    }

    for (int i = 0; i < opts.n_clients; i++) {
        args[i].id = i;
        args[i].shared = &shared;
        args[i].latencies_ms = all_lat + (size_t)i * (size_t)opts.n_msgs;
        if (pthread_create(&threads[i], NULL, worker_thread, &args[i]) != 0) {
            fprintf(stderr, "chat-bench: pthread_create failed at %d\n", i);
            return 1;
        }
    }

    int setup_ok_cnt = 0;
    size_t total_ok = 0;
    size_t total_err = 0;
    size_t total_push = 0;

    for (int i = 0; i < opts.n_clients; i++) {
        pthread_join(threads[i], NULL);
        if (args[i].setup_ok) {
            setup_ok_cnt++;
        }
        total_ok += args[i].ok_count;
        total_err += args[i].err_count;
        total_push += args[i].push_count;
    }

    /* Compact successful latencies into a contiguous slice for stats. */
    double *flat = malloc((total_ok > 0 ? total_ok : 1) * sizeof(double));
    size_t pos = 0;
    for (int i = 0; i < opts.n_clients; i++) {
        if (args[i].ok_count > 0) {
            memcpy(flat + pos, args[i].latencies_ms,
                   args[i].ok_count * sizeof(double));
            pos += args[i].ok_count;
        }
    }

    double elapsed_sec = diff_ms(&shared.t_start, &shared.t_end) / 1000.0;
    BenchSummary sum;
    bench_stats_compute(flat, total_ok, total_err, elapsed_sec, &sum);

    printf("=== chat-bench summary ===\n");
    printf("Target: %s:%u  clients=%d  msgs/client=%d  setup_ok=%d/%d\n",
           opts.host, (unsigned)opts.port, opts.n_clients, opts.n_msgs,
           setup_ok_cnt, opts.n_clients);
    if (shared.proof_ok) {
        printf("Concurrent proof: server reports online_users=%u "
               "(expected >= %d), total_rooms=%u, total_requests=%llu\n",
               (unsigned)shared.proof_online_users, opts.n_clients,
               (unsigned)shared.proof_total_rooms,
               (unsigned long long)shared.proof_total_requests);
    } else {
        printf("Concurrent proof: FAILED to query OP_SERVER_INFO_REQ\n");
    }
    printf("Requests: ok=%zu  failed=%zu  pushes_received=%zu  elapsed=%.3fs\n",
           sum.total_ok, sum.total_err, total_push, sum.elapsed_sec);
    printf("Throughput: %.2f req/s\n", sum.throughput_rps);
    printf("Latency (ms): min=%.2f  avg=%.2f  p50=%.2f  p95=%.2f  p99=%.2f  max=%.2f\n",
           sum.min_ms, sum.avg_ms, sum.p50_ms, sum.p95_ms, sum.p99_ms, sum.max_ms);

    int exit_code = 0;
    if (setup_ok_cnt != opts.n_clients || !shared.proof_ok ||
        shared.proof_online_users < (uint32_t)opts.n_clients ||
        sum.total_err > 0) {
        exit_code = 1;
    }

    free(flat);
    free(all_lat);
    free(args);
    free(threads);
    pthread_barrier_destroy(&shared.barrier_online);
    pthread_barrier_destroy(&shared.barrier_start);
    pthread_barrier_destroy(&shared.barrier_done);
    return exit_code;
}

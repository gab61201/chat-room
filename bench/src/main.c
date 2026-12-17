#define _POSIX_C_SOURCE 200809L

#include "bench_config.h"
#include "bench_stats.h"
#include "bench_worker.h"

#include "conn.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int query_server_info(const char *host, uint16_t port, int timeout_ms,
                             CliServerInfo *out) {
    CliConn c;
    if (cli_connect(&c, host, port, timeout_ms) != CLI_OK) {
        return -1;
    }
    int rc = cli_server_info(&c, out);
    cli_close(&c);
    return (rc == CLI_OK) ? 0 : -1;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    BenchConfig cfg;
    int prc = bench_parse_args(argc, argv, &cfg);
    if (prc == 1) {
        bench_print_usage(stdout, argv[0]);
        return 0;
    }
    if (prc != 0) {
        bench_print_usage(stderr, argv[0]);
        return 2;
    }

    CliServerInfo info_before = {0};
    if (query_server_info(cfg.host, cfg.port, cfg.timeout_ms,
                          &info_before) != 0) {
        fprintf(stderr, "chat-bench: cannot connect to %s:%u\n",
                cfg.host, (unsigned)cfg.port);
        return 1;
    }

    char room_name[64];
    snprintf(room_name, sizeof room_name, "bench_%ld_%lu",
             (long)getpid(), (unsigned long)time(NULL));
    uint32_t room_id = 0;
    if (bench_setup_room(cfg.host, cfg.port, cfg.timeout_ms,
                         room_name, &room_id) != 0) {
        fprintf(stderr, "chat-bench: failed to create test room on %s:%u\n",
                cfg.host, (unsigned)cfg.port);
        return 1;
    }

    size_t n = (size_t)cfg.n_clients;
    size_t m = (size_t)cfg.msgs_per_client;
    size_t max_samples = n * m;

    BenchWorkerArg *workers = calloc(n, sizeof *workers);
    pthread_t *threads = calloc(n, sizeof *threads);
    double *all_samples = calloc(max_samples, sizeof *all_samples);
    if (workers == NULL || threads == NULL || all_samples == NULL) {
        fprintf(stderr, "chat-bench: out of memory\n");
        free(workers);
        free(threads);
        free(all_samples);
        return 1;
    }

    pthread_barrier_t b_online, b_start, b_done;
    if (pthread_barrier_init(&b_online, NULL, (unsigned)(n + 1)) != 0 ||
        pthread_barrier_init(&b_start, NULL, (unsigned)(n + 1)) != 0 ||
        pthread_barrier_init(&b_done, NULL, (unsigned)(n + 1)) != 0) {
        fprintf(stderr, "chat-bench: pthread_barrier_init failed\n");
        free(workers);
        free(threads);
        free(all_samples);
        return 1;
    }

    size_t spawned = 0;
    for (size_t i = 0; i < n; i++) {
        workers[i] = (BenchWorkerArg){
            .id = (int)i,
            .host = cfg.host,
            .port = cfg.port,
            .timeout_ms = cfg.timeout_ms,
            .room_id = room_id,
            .msgs_per_client = cfg.msgs_per_client,
            .barrier_online = &b_online,
            .barrier_start = &b_start,
            .barrier_done = &b_done,
            .samples_ms = all_samples + (i * m),
        };
        if (pthread_create(&threads[i], NULL, bench_worker_run,
                           &workers[i]) != 0) {
            fprintf(stderr, "chat-bench: pthread_create failed at %zu\n", i);
            break;
        }
        spawned++;
    }

    if (spawned < n) {
        fprintf(stderr, "chat-bench: only spawned %zu/%zu threads\n",
                spawned, n);
        /* Abort process cleanly since barriers expect n + 1 participants. */
        return 1;
    }

    pthread_barrier_wait(&b_online);

    CliServerInfo info_peak = {0};
    int peak_ok = (query_server_info(cfg.host, cfg.port, cfg.timeout_ms,
                                     &info_peak) == 0);

    double t0 = now_sec();
    pthread_barrier_wait(&b_start);
    pthread_barrier_wait(&b_done);
    double elapsed_sec = now_sec() - t0;

    for (size_t i = 0; i < n; i++) {
        pthread_join(threads[i], NULL);
    }

    pthread_barrier_destroy(&b_online);
    pthread_barrier_destroy(&b_start);
    pthread_barrier_destroy(&b_done);

    CliServerInfo info_after = {0};
    (void)query_server_info(cfg.host, cfg.port, cfg.timeout_ms, &info_after);

    /* Compact successful latency samples into a contiguous prefix. */
    size_t total_ok = 0;
    size_t total_err = 0;
    size_t total_pushes = 0;
    size_t setup_failures = 0;

    double *compact = calloc(max_samples > 0 ? max_samples : 1,
                             sizeof *compact);
    if (compact == NULL) {
        fprintf(stderr, "chat-bench: out of memory\n");
        free(workers);
        free(threads);
        free(all_samples);
        return 1;
    }

    for (size_t i = 0; i < n; i++) {
        if (workers[i].setup_err != 0) {
            setup_failures++;
        }
        total_err += workers[i].err_count;
        total_pushes += workers[i].push_count;
        for (size_t j = 0; j < workers[i].ok_count; j++) {
            compact[total_ok++] = workers[i].samples_ms[j];
        }
    }

    BenchSummary sum;
    bench_stats_compute(compact, total_ok, total_err, elapsed_sec, &sum);

    uint64_t req_delta = (info_after.total_requests >= info_before.total_requests)
                             ? (info_after.total_requests - info_before.total_requests)
                             : 0;

    printf("=== Chat-Room Stress Test Report ===\n");
    printf("Target            : %s:%u (room_id=%u)\n",
           cfg.host, (unsigned)cfg.port, room_id);
    printf("Concurrency       : %d threads x %d msgs/thread\n",
           cfg.n_clients, cfg.msgs_per_client);
    printf("Peak Online Users : %u (server SHM, expected >= %d)\n",
           peak_ok ? info_peak.online_users : 0U, cfg.n_clients);
    printf("Server Req Delta  : %llu (server SHM total_requests)\n",
           (unsigned long long)req_delta);
    printf("Setup Failures    : %zu\n", setup_failures);
    printf("Messages OK / Err : %zu / %zu (pushes received: %zu)\n",
           sum.total_ok, sum.total_err, total_pushes);
    printf("Elapsed Time      : %.3f s\n", sum.elapsed_sec);
    printf("Throughput        : %.2f req/s\n", sum.throughput_rps);
    printf("Latency (ms)      : min=%.3f  avg=%.3f  p50=%.3f  p95=%.3f  p99=%.3f  max=%.3f\n",
           sum.min_ms, sum.avg_ms, sum.p50_ms,
           sum.p95_ms, sum.p99_ms, sum.max_ms);

    free(compact);
    free(workers);
    free(threads);
    free(all_samples);

    if (setup_failures > 0 || total_err > 0 || !peak_ok ||
        info_peak.online_users < (uint32_t)cfg.n_clients) {
        return 1;
    }
    return 0;
}

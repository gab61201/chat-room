#ifndef CHAT_BENCH_WORKER_H
#define CHAT_BENCH_WORKER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int id;
    const char *host;
    uint16_t port;
    int timeout_ms;
    uint32_t room_id;
    int msgs_per_client;
    pthread_barrier_t *barrier_online;
    pthread_barrier_t *barrier_start;
    pthread_barrier_t *barrier_done;

    /* Output fields populated by bench_worker_run (caller owns samples_ms). */
    double *samples_ms;
    size_t ok_count;
    size_t err_count;
    size_t push_count;
    int setup_err;
} BenchWorkerArg;

/* Connects with a reusable control account, creates a public room named
 * room_name, writes its room_id to *out_room_id, and logs out.
 * Returns 0 on success, -1 on failure. */
int bench_setup_room(const char *host, uint16_t port, int timeout_ms,
                     const char *room_name, uint32_t *out_room_id);

/* Thread entry point for one simulated stress client.
 * Reuses existing client/ modules (conn, link, chat) over libchatnet.a. */
void *bench_worker_run(void *arg);

#endif /* CHAT_BENCH_WORKER_H */

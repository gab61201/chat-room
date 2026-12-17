#ifndef CHAT_BENCH_STATS_H
#define CHAT_BENCH_STATS_H

#include <stddef.h>

typedef struct {
    size_t total_ok;
    size_t total_err;
    double elapsed_sec;
    double throughput_rps;
    double min_ms;
    double avg_ms;
    double p50_ms;
    double p95_ms;
    double p99_ms;
    double max_ms;
} BenchSummary;

/* Computes throughput and latency distribution (min/avg/p50/p95/p99/max ms)
 * from samples_ms (sorted in place). Returns 0 on success, -1 on invalid args. */
int bench_stats_compute(double *samples_ms, size_t n_samples,
                        size_t total_err, double elapsed_sec,
                        BenchSummary *out);

#endif /* CHAT_BENCH_STATS_H */

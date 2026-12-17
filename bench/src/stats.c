#include "bench_stats.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) {
        return -1;
    }
    if (da > db) {
        return 1;
    }
    return 0;
}

static double percentile_sorted(const double *sorted, size_t n, double p) {
    if (n == 0) {
        return 0.0;
    }
    double rank = ceil(p * (double)n);
    size_t idx = (rank <= 1.0) ? 0U : (size_t)(rank - 1.0);
    if (idx >= n) {
        idx = n - 1U;
    }
    return sorted[idx];
}

int bench_stats_compute(double *samples_ms, size_t n_samples,
                        size_t total_err, double elapsed_sec,
                        BenchSummary *out) {
    if (out == NULL || (samples_ms == NULL && n_samples > 0)) {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    out->total_ok = n_samples;
    out->total_err = total_err;
    out->elapsed_sec = elapsed_sec;
    out->throughput_rps =
        (elapsed_sec > 0.0) ? ((double)n_samples / elapsed_sec) : 0.0;

    if (n_samples == 0) {
        return 0;
    }

    qsort(samples_ms, n_samples, sizeof(double), cmp_double);

    double sum = 0.0;
    for (size_t i = 0; i < n_samples; i++) {
        sum += samples_ms[i];
    }

    out->min_ms = samples_ms[0];
    out->max_ms = samples_ms[n_samples - 1U];
    out->avg_ms = sum / (double)n_samples;
    out->p50_ms = percentile_sorted(samples_ms, n_samples, 0.50);
    out->p95_ms = percentile_sorted(samples_ms, n_samples, 0.95);
    out->p99_ms = percentile_sorted(samples_ms, n_samples, 0.99);
    return 0;
}

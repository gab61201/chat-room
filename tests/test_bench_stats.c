#include "bench_stats.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static int approx(double a, double b) {
    return fabs(a - b) < 1e-6;
}

static void test_invalid_args(void) {
    double s[2] = {1.0, 2.0};
    BenchSummary out;
    assert(bench_stats_compute(s, 2, 0, 1.0, NULL) == -1);
    assert(bench_stats_compute(NULL, 2, 0, 1.0, &out) == -1);
}

static void test_empty_samples(void) {
    BenchSummary out;
    assert(bench_stats_compute(NULL, 0, 5, 2.0, &out) == 0);
    assert(out.total_ok == 0);
    assert(out.total_err == 5);
    assert(approx(out.elapsed_sec, 2.0));
    assert(approx(out.throughput_rps, 0.0));
    assert(approx(out.min_ms, 0.0));
    assert(approx(out.avg_ms, 0.0));
    assert(approx(out.p50_ms, 0.0));
    assert(approx(out.p95_ms, 0.0));
    assert(approx(out.p99_ms, 0.0));
    assert(approx(out.max_ms, 0.0));
}

static void test_single_sample_and_zero_elapsed(void) {
    double s[1] = {4.25};
    BenchSummary out;
    assert(bench_stats_compute(s, 1, 0, 0.0, &out) == 0);
    assert(out.total_ok == 1);
    assert(approx(out.throughput_rps, 0.0));
    assert(approx(out.min_ms, 4.25));
    assert(approx(out.avg_ms, 4.25));
    assert(approx(out.p50_ms, 4.25));
    assert(approx(out.p95_ms, 4.25));
    assert(approx(out.p99_ms, 4.25));
    assert(approx(out.max_ms, 4.25));
}

static void test_hundred_unsorted_samples(void) {
    double s[100];
    /* Fill 100.0 down to 1.0 to ensure sorting happens in place. */
    for (int i = 0; i < 100; i++) {
        s[i] = (double)(100 - i);
    }
    BenchSummary out;
    assert(bench_stats_compute(s, 100, 3, 0.5, &out) == 0);
    assert(out.total_ok == 100);
    assert(out.total_err == 3);
    assert(approx(out.elapsed_sec, 0.5));
    assert(approx(out.throughput_rps, 200.0));
    assert(approx(out.min_ms, 1.0));
    assert(approx(out.avg_ms, 50.5));
    assert(approx(out.p50_ms, 50.0));
    assert(approx(out.p95_ms, 95.0));
    assert(approx(out.p99_ms, 99.0));
    assert(approx(out.max_ms, 100.0));
}

int main(void) {
    test_invalid_args();
    test_empty_samples();
    test_single_sample_and_zero_elapsed();
    test_hundred_unsorted_samples();
    printf("test_bench_stats: all tests passed\n");
    return 0;
}

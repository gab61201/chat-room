#include "bench_config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_defaults(void) {
    char *argv[] = {"chat-bench"};
    BenchConfig cfg;
    assert(bench_parse_args(1, argv, &cfg) == 0);
    assert(strcmp(cfg.host, BENCH_DEFAULT_HOST) == 0);
    assert(cfg.port == BENCH_DEFAULT_PORT);
    assert(cfg.n_clients == BENCH_DEFAULT_CLIENTS);
    assert(cfg.msgs_per_client == BENCH_DEFAULT_MSGS);
    assert(cfg.msgs_per_client == 1);
    assert(cfg.timeout_ms == BENCH_DEFAULT_TIMEOUT_MS);
}

static void test_custom_values(void) {
    char *argv[] = {
        "chat-bench", "-h", "10.0.0.2", "-p", "9001",
        "-n", "150", "-m", "25", "-t", "5000"
    };
    BenchConfig cfg;
    assert(bench_parse_args(11, argv, &cfg) == 0);
    assert(strcmp(cfg.host, "10.0.0.2") == 0);
    assert(cfg.port == 9001);
    assert(cfg.n_clients == 150);
    assert(cfg.msgs_per_client == 25);
    assert(cfg.timeout_ms == 5000);
}

static void test_help_flag(void) {
    char *argv[] = {"chat-bench", "--help"};
    BenchConfig cfg;
    assert(bench_parse_args(2, argv, &cfg) == 1);
}

static void test_invalid_inputs(void) {
    BenchConfig cfg;
    assert(bench_parse_args(1, NULL, &cfg) == -1);
    char *a0[] = {"chat-bench"};
    assert(bench_parse_args(1, a0, NULL) == -1);

    char *bad_port[] = {"chat-bench", "-p", "70000"};
    assert(bench_parse_args(3, bad_port, &cfg) == -1);

    char *zero_clients[] = {"chat-bench", "-n", "0"};
    assert(bench_parse_args(3, zero_clients, &cfg) == -1);

    char *too_many_clients[] = {"chat-bench", "-n", "1001"};
    assert(bench_parse_args(3, too_many_clients, &cfg) == -1);

    char *bad_msgs[] = {"chat-bench", "-m", "abc"};
    assert(bench_parse_args(3, bad_msgs, &cfg) == -1);

    char *low_timeout[] = {"chat-bench", "-t", "50"};
    assert(bench_parse_args(3, low_timeout, &cfg) == -1);

    char *missing_val[] = {"chat-bench", "-p"};
    assert(bench_parse_args(2, missing_val, &cfg) == -1);

    char *unknown[] = {"chat-bench", "-x"};
    assert(bench_parse_args(2, unknown, &cfg) == -1);
}

int main(void) {
    test_defaults();
    test_custom_values();
    test_help_flag();
    test_invalid_inputs();
    printf("test_bench_config: all tests passed\n");
    return 0;
}

#define _POSIX_C_SOURCE 200809L

#include "bench_worker.h"
#include "conn.h"

#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_PORT 18911U

static pid_t start_server(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl("./build/chat-server", "chat-server",
              "-h", "127.0.0.1", "-p", "18911", "-w", "2", (char *)NULL);
        _exit(127);
    }
    /* Wait for server to accept TCP connections. */
    for (int i = 0; i < 50; i++) {
        CliConn c;
        if (cli_connect(&c, "127.0.0.1", TEST_PORT, 500) == CLI_OK) {
            CliServerInfo info;
            int ok = (cli_server_info(&c, &info) == CLI_OK);
            cli_close(&c);
            if (ok) {
                return pid;
            }
        }
        struct timespec ts = {0, 50 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    assert(!"server did not start in time");
    return -1;
}

static void stop_server(pid_t pid) {
    kill(pid, SIGTERM);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int main(void) {
    pid_t srv = start_server();

    char room_name[64];
    snprintf(room_name, sizeof room_name, "test_bw_%ld", (long)getpid());
    uint32_t room_id = 0;
    assert(bench_setup_room("127.0.0.1", TEST_PORT, 5000, room_name, &room_id) == 0);
    assert(room_id > 0);

    enum { N = 4, M = 3 };
    pthread_barrier_t b_online, b_start, b_done;
    assert(pthread_barrier_init(&b_online, NULL, N + 1) == 0);
    assert(pthread_barrier_init(&b_start, NULL, N + 1) == 0);
    assert(pthread_barrier_init(&b_done, NULL, N + 1) == 0);

    BenchWorkerArg args[N];
    double samples[N][M];
    pthread_t tids[N];

    for (int i = 0; i < N; i++) {
        args[i] = (BenchWorkerArg){
            .id = i,
            .host = "127.0.0.1",
            .port = TEST_PORT,
            .timeout_ms = 5000,
            .room_id = room_id,
            .msgs_per_client = M,
            .barrier_online = &b_online,
            .barrier_start = &b_start,
            .barrier_done = &b_done,
            .samples_ms = samples[i],
        };
        assert(pthread_create(&tids[i], NULL, bench_worker_run, &args[i]) == 0);
    }

    pthread_barrier_wait(&b_online);

    /* Verify all N simulated clients are concurrently online in server SHM. */
    CliConn probe;
    assert(cli_connect(&probe, "127.0.0.1", TEST_PORT, 5000) == CLI_OK);
    CliServerInfo info;
    assert(cli_server_info(&probe, &info) == CLI_OK);
    cli_close(&probe);
    assert(info.online_users >= N);

    pthread_barrier_wait(&b_start);
    pthread_barrier_wait(&b_done);

    for (int i = 0; i < N; i++) {
        assert(pthread_join(tids[i], NULL) == 0);
        assert(args[i].setup_err == 0);
        assert(args[i].ok_count == M);
        assert(args[i].err_count == 0);
        for (int j = 0; j < M; j++) {
            assert(samples[i][j] >= 0.0);
        }
    }

    pthread_barrier_destroy(&b_online);
    pthread_barrier_destroy(&b_start);
    pthread_barrier_destroy(&b_done);

    stop_server(srv);
    printf("test_bench_worker: all tests passed\n");
    return 0;
}

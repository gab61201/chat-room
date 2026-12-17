#define _POSIX_C_SOURCE 200809L

#include "conn.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 18912U

static int run_cmd_capture(char *const argv[], char *out, size_t out_cap) {
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    size_t len = 0;
    while (out != NULL && len + 1 < out_cap) {
        ssize_t n = read(pfd[0], out + len, out_cap - 1 - len);
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
    }
    if (out != NULL && out_cap > 0) {
        out[len] = '\0';
    }
    close(pfd[0]);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st));
    return WEXITSTATUS(st);
}

static pid_t start_server(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl("./build/chat-server", "chat-server",
              "-h", "127.0.0.1", "-p", "18912", "-w", "4", (char *)NULL);
        _exit(127);
    }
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
    assert(!"server did not start");
    return -1;
}

static void stop_server(pid_t pid) {
    kill(pid, SIGTERM);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int main(void) {
    char buf[4096];

    /* 1. --help exits 0. */
    char *help_argv[] = {"./build/chat-bench", "--help", NULL};
    assert(run_cmd_capture(help_argv, buf, sizeof buf) == 0);

    /* 2. Bad CLI arg exits 2. */
    char *bad_argv[] = {"./build/chat-bench", "-n", "0", NULL};
    assert(run_cmd_capture(bad_argv, buf, sizeof buf) == 2);

    /* 3. Real 100-concurrent-client stress test against chat-server. */
    pid_t srv = start_server();
    char *bench_argv[] = {
        "./build/chat-bench",
        "-h", "127.0.0.1", "-p", "18912",
        "-n", "100", "-m", "5",
        NULL
    };
    int rc = run_cmd_capture(bench_argv, buf, sizeof buf);
    stop_server(srv);

    if (rc != 0) {
        fprintf(stderr, "chat-bench failed (rc=%d):\n%s\n", rc, buf);
    }
    assert(rc == 0);
    assert(strstr(buf, "Peak Online Users") != NULL);
    assert(strstr(buf, "Throughput") != NULL);
    assert(strstr(buf, "Latency") != NULL);

    printf("test_bench_main: all tests passed (100 concurrent clients verified)\n");
    return 0;
}

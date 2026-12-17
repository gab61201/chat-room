#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

/* Black-box integration test for build/chat-bench:
 * spawns the real chat-server, runs chat-bench with >= 10 concurrent clients,
 * verifies exit code 0, online_users proof >= N, zero failures, and latency output. */

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_BIN "./build/chat-server"
#define BENCH_BIN  "./build/chat-bench"
#define TEST_PORT  18893

static pid_t g_srv = -1;

static void rm_db(void) {
    unlink("./build/chat.db");
    unlink("./build/chat.db-wal");
    unlink("./build/chat.db-shm");
}

static void cleanup_srv(void) {
    if (g_srv > 0) {
        kill(g_srv, SIGKILL);
        int st;
        waitpid(g_srv, &st, 0);
        g_srv = -1;
    }
    shm_unlink("/chat_shm");
    rm_db();
}

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000 * 1000};
    nanosleep(&ts, NULL);
}

static int wait_listening(uint16_t port) {
    for (int i = 0; i < 40; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
            close(fd);
            return 0;
        }
        close(fd);
        nap_ms(50);
    }
    return -1;
}

static int run_bench(char *const argv[], char *out, size_t out_cap) {
    int p[2];
    assert(pipe(p) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        close(p[0]);
        close(p[1]);
        execv(BENCH_BIN, argv);
        _exit(127);
    }
    close(p[1]);
    size_t got = 0;
    for (;;) {
        ssize_t n = read(p[0], out + got, out_cap - 1 - got);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
        if (got >= out_cap - 1) {
            break;
        }
    }
    out[got] = '\0';
    close(p[0]);

    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void test_bad_args_exit_2(void) {
    char out[1024];
    char *argv[] = {(char *)BENCH_BIN, (char *)"-n", (char *)"0", NULL};
    int rc = run_bench(argv, out, sizeof(out));
    assert(rc == 2);
}

static void test_concurrent_12_clients(void) {
    shm_unlink("/chat_shm");
    rm_db();

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", TEST_PORT);

    pid_t srv = fork();
    assert(srv >= 0);
    if (srv == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        char *argv[] = {(char *)SERVER_BIN, (char *)"-p", port_str,
                        (char *)"-w", (char *)"2", NULL};
        execv(SERVER_BIN, argv);
        _exit(127);
    }
    g_srv = srv;
    assert(wait_listening(TEST_PORT) == 0);

    char out[4096];
    char *bargv[] = {(char *)BENCH_BIN,
                     (char *)"-h", (char *)"127.0.0.1",
                     (char *)"-p", port_str,
                     (char *)"-n", (char *)"12",
                     (char *)"-m", (char *)"5",
                     NULL};
    int rc = run_bench(bargv, out, sizeof(out));
    printf("%s", out);
    assert(rc == 0);
    assert(strstr(out, "Concurrent proof: server reports online_users=") != NULL);
    assert(strstr(out, "failed=0") != NULL);
    assert(strstr(out, "Throughput:") != NULL);
    assert(strstr(out, "p99=") != NULL);

    /* Parse online_users and verify >= 12 */
    const char *p = strstr(out, "online_users=");
    assert(p != NULL);
    unsigned long online = strtoul(p + strlen("online_users="), NULL, 10);
    assert(online >= 12);

    assert(kill(srv, SIGTERM) == 0);
    int st = 0;
    assert(waitpid(srv, &st, 0) == srv);
    g_srv = -1;
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    shm_unlink("/chat_shm");
    rm_db();
}

int main(void) {
    atexit(cleanup_srv);
    alarm(60);
    test_bad_args_exit_2();
    test_concurrent_12_clients();
    printf("test_bench_main: all tests passed\n");
    return 0;
}

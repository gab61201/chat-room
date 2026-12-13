#define _POSIX_C_SOURCE 200809L

#include "client_main.h"

#include "conn.h"
#include "prompt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_HOST "127.0.0.1"
#define DEFAULT_PORT 8888

/* Exit codes (docs/client_main.md §5). */
#define EXIT_OKAY      0
#define EXIT_REJECTED  1
#define EXIT_USAGE     2
#define EXIT_NETWORK   3

typedef enum { MODE_INFO, MODE_REGISTER, MODE_LOGIN } Mode;

typedef struct {
    const char *host;
    uint16_t port;
    Mode mode;
} Options;

static void usage(const char *prog) {
    fprintf(stderr,
            "用法：%s [-h host] [-p port] [-r | -l]\n"
            "\n"
            "  （無 -r/-l）  查詢伺服器狀態（線上人數、聊天室數、總請求數）\n"
            "  -r          註冊新帳號\n"
            "  -l          登入\n"
            "  -h host     伺服器位址（IPv4/IPv6/主機名，預設 %s）\n"
            "  -p port     伺服器埠（1–65535，預設 %d）\n",
            prog, DEFAULT_HOST, DEFAULT_PORT);
}

/* --- argument parsing --- */

static int parse_port(const char *s, uint16_t *out) {
    if (s == NULL || *s == '\0') {
        return -1;
    }
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (*end != '\0' || v < 1 || v > 65535) {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

/* Returns 0 on success, -1 on bad arguments (caller prints usage). */
static int parse_args(int argc, char **argv, Options *o) {
    o->host = DEFAULT_HOST;
    o->port = DEFAULT_PORT;
    o->mode = MODE_INFO;
    int mode_set = 0;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0) {
            if (i + 1 >= argc) {
                return -1;
            }
            o->host = argv[++i];
        } else if (strcmp(a, "-p") == 0) {
            if (i + 1 >= argc || parse_port(argv[++i], &o->port) != 0) {
                return -1;
            }
        } else if (strcmp(a, "-r") == 0 || strcmp(a, "-l") == 0) {
            if (mode_set) {
                return -1; /* -r and -l are mutually exclusive */
            }
            o->mode = (a[1] == 'r') ? MODE_REGISTER : MODE_LOGIN;
            mode_set = 1;
        } else {
            return -1;
        }
    }
    return 0;
}

/* --- result reporting --- */

/* Prints a business failure (status > 0, packet.md §4.8) and returns
 * EXIT_REJECTED. */
static int report_status(int status) {
    switch (status) {
    case 1:  fputs("帳號或密碼錯誤\n", stderr); break;
    case 2:  fputs("帳號已被使用\n", stderr); break;
    case 3:  fputs("帳號因連續登入失敗暫時封鎖，請稍後再試\n", stderr); break;
    case 9:  fputs("輸入格式不正確\n", stderr); break;
    case 10: fputs("伺服器內部錯誤\n", stderr); break;
    default: fprintf(stderr, "失敗（status = %d）\n", status); break;
    }
    return EXIT_REJECTED;
}

/* Prints a local CliError and returns EXIT_NETWORK. */
static int report_cli_error(const CliConn *c, const Options *o, int rc) {
    switch (rc) {
    case CLI_ERR_CONNECT:
        fprintf(stderr, "無法連線到 %s:%u\n", o->host, (unsigned)o->port);
        break;
    case CLI_ERR_TIMEOUT:
        fprintf(stderr, "等待伺服器回應逾時\n");
        break;
    case CLI_ERR_CLOSED:
        fprintf(stderr, "伺服器關閉了連線\n");
        break;
    case CLI_ERR_PROTO:
        fprintf(stderr, "收到無法解析的伺服器回應\n");
        break;
    case CLI_ERR_SERVER:
        fprintf(stderr, "伺服器錯誤 %u：%s\n", (unsigned)c->last_err_code,
                c->last_err_msg);
        break;
    default:
        fprintf(stderr, "網路錯誤（%d）\n", rc);
        break;
    }
    return EXIT_NETWORK;
}

/* Maps a wrapper result (status >= 0 or CliError < 0) to an exit code,
 * reporting any failure. */
static int report_result(const CliConn *c, const Options *o, int rc) {
    if (rc < 0) {
        return report_cli_error(c, o, rc);
    }
    if (rc > 0) {
        return report_status(rc);
    }
    return EXIT_OKAY;
}

/* --- modes --- */

static int run_info(CliConn *c, const Options *o) {
    CliServerInfo info;
    int rc = cli_server_info(c, &info);
    if (rc != CLI_OK) {
        return report_cli_error(c, o, rc);
    }
    printf("線上人數：%u\n", (unsigned)info.online_users);
    printf("聊天室數：%u\n", (unsigned)info.total_rooms);
    printf("總請求數：%llu\n", (unsigned long long)info.total_requests);
    return EXIT_OKAY;
}

typedef struct {
    char account[CLI_ACCOUNT_MAX + 1];
    char password[CLI_PASSWORD_MAX + 1];
    char username[CLI_USERNAME_MAX + 1];
} Credentials;

static int input_login(Credentials *cr) {
    if (prompt_field(stdin, stderr, "帳號", cr->account,
                     CLI_ACCOUNT_MAX, 0) != PROMPT_OK ||
        prompt_field(stdin, stderr, "密碼", cr->password,
                     CLI_PASSWORD_MAX, 1) != PROMPT_OK) {
        return -1;
    }
    return 0;
}

/* Register asks for the login fields, then a confirmation and a name. */
static int input_register(Credentials *cr) {
    char confirm[CLI_PASSWORD_MAX + 1];
    if (input_login(cr) != 0 ||
        prompt_field(stdin, stderr, "確認密碼", confirm,
                     CLI_PASSWORD_MAX, 1) != PROMPT_OK) {
        return -1;
    }
    if (strcmp(cr->password, confirm) != 0) {
        fputs("兩次輸入的密碼不一致\n", stderr);
        return -1;
    }
    return prompt_field(stdin, stderr, "顯示名稱", cr->username,
                        CLI_USERNAME_MAX, 0) == PROMPT_OK ? 0 : -1;
}

static int run_register(CliConn *c, const Options *o, const Credentials *cr) {
    uint32_t uid = 0;
    int code = report_result(
        c, o, cli_register(c, cr->account, cr->password, cr->username, &uid));
    if (code == EXIT_OKAY) {
        printf("註冊成功：user_id = %u\n", (unsigned)uid);
    }
    return code;
}

static int run_login(CliConn *c, const Options *o, const Credentials *cr) {
    uint32_t uid = 0;
    char name[CLI_USERNAME_MAX + 1];
    int code = report_result(
        c, o, cli_login(c, cr->account, cr->password, &uid, name, sizeof name));
    if (code == EXIT_OKAY) {
        printf("登入成功：%s（user_id = %u）\n", name, (unsigned)uid);
        /* Unit 4 replaces this with the receiver loop and TUI. */
        cli_logout(c);
    }
    return code;
}

/* --- entry --- */

int chat_room_main(int argc, char **argv) {
    Options o;
    if (parse_args(argc, argv, &o) != 0) {
        usage(argc > 0 ? argv[0] : "chat-room");
        return EXIT_USAGE;
    }

    /* Input and local checks happen before any connection attempt. */
    Credentials cr;
    if (o.mode == MODE_REGISTER && input_register(&cr) != 0) {
        return EXIT_REJECTED;
    }
    if (o.mode == MODE_LOGIN && input_login(&cr) != 0) {
        return EXIT_REJECTED;
    }

    CliConn c;
    int rc = cli_connect(&c, o.host, o.port, CLI_DEFAULT_TIMEOUT_MS);
    if (rc != CLI_OK) {
        return report_cli_error(&c, &o, rc);
    }

    int code;
    switch (o.mode) {
    case MODE_REGISTER:
        code = run_register(&c, &o, &cr);
        break;
    case MODE_LOGIN:
        code = run_login(&c, &o, &cr);
        break;
    default:
        code = run_info(&c, &o);
        break;
    }
    cli_close(&c);
    return code;
}

int main(int argc, char **argv) {
    return chat_room_main(argc, argv);
}

#define _POSIX_C_SOURCE 200809L

#include "client_main.h"

#include "app.h"
#include "conn.h"
#include "link.h"
#include "prompt.h"
#include "protocol.h"
#include "tui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
            "Usage: %s [-h host] [-p port] [-r | -l]\n"
            "\n"
            "  (no -r/-l)  Query server status (online users, total rooms, total requests)\n"
            "  -r          Register a new account\n"
            "  -l          Log in\n"
            "  -h host     Server address (IPv4/IPv6/hostname, default %s)\n"
            "  -p port     Server port (1-65535, default %d)\n",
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
    const char *t = cli_status_text(status);
    if (t != NULL) {
        fprintf(stderr, "%s\n", t);
    } else {
        fprintf(stderr, "Failed (status = %d)\n", status);
    }
    return EXIT_REJECTED;
}

/* Prints a local CliError and returns EXIT_NETWORK. Connection and
 * server errors carry extra detail; the rest use cli_error_text. */
static int report_cli_error(const CliConn *c, const Options *o, int rc) {
    if (rc == CLI_ERR_CONNECT) {
        fprintf(stderr, "Unable to connect to %s:%u\n", o->host, (unsigned)o->port);
    } else if (rc == CLI_ERR_SERVER) {
        fprintf(stderr, "Server error %u: %s\n", (unsigned)c->last_err_code,
                c->last_err_msg);
    } else {
        const char *t = cli_error_text(rc);
        fprintf(stderr, "%s\n", t != NULL ? t : "Network error");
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
    printf("Online users: %u\n", (unsigned)info.online_users);
    printf("Total rooms: %u\n", (unsigned)info.total_rooms);
    printf("Total requests: %llu\n", (unsigned long long)info.total_requests);
    return EXIT_OKAY;
}

typedef struct {
    char account[CLI_ACCOUNT_MAX + 1];
    char password[CLI_PASSWORD_MAX + 1];
    char username[CLI_USERNAME_MAX + 1];
} Credentials;

static int input_login(Credentials *cr) {
    if (prompt_field(stdin, stderr, "Account", cr->account,
                     CLI_ACCOUNT_MAX, 0) != PROMPT_OK ||
        prompt_field(stdin, stderr, "Password", cr->password,
                     CLI_PASSWORD_MAX, 1) != PROMPT_OK) {
        return -1;
    }
    return 0;
}

/* Register asks for the login fields, then a confirmation and a name. */
static int input_register(Credentials *cr) {
    char confirm[CLI_PASSWORD_MAX + 1];
    if (input_login(cr) != 0 ||
        prompt_field(stdin, stderr, "Confirm password", confirm,
                     CLI_PASSWORD_MAX, 1) != PROMPT_OK) {
        return -1;
    }
    if (strcmp(cr->password, confirm) != 0) {
        fputs("Passwords do not match\n", stderr);
        return -1;
    }
    return prompt_field(stdin, stderr, "Username", cr->username,
                        CLI_USERNAME_MAX, 0) == PROMPT_OK ? 0 : -1;
}

static int run_register(CliConn *c, const Options *o, const Credentials *cr) {
    uint32_t uid = 0;
    int code = report_result(
        c, o, cli_register(c, cr->account, cr->password, cr->username, &uid));
    if (code == EXIT_OKAY) {
        printf("Registration succeeded: user_id = %u\n", (unsigned)uid);
    }
    return code;
}

/* The chat screen after a successful login (docs/client_tui.md §5).
 * The link owns c until it is stopped; c is closed by the caller. */
static int run_chat(CliConn *c, const char *name) {
    static CliLink link; /* one chat session per process */
    static App app;
    if (app_init(&app, &link, name) != 0) {
        fputs("Unable to initialize chat screen\n", stderr);
        cli_logout(c);
        return EXIT_NETWORK;
    }
    CliLinkHandlers h = app_handlers(&app);
    int rc = cli_link_start(&link, c, &h, 0);
    if (rc != CLI_OK) {
        app_destroy(&app);
        fputs("Unable to start receiver thread\n", stderr);
        cli_logout(c);
        return EXIT_NETWORK;
    }
    applog_append(&app.log, "Welcome, %s! Type /help for commands, /quit to exit", name);

    int reason = tui_run(&app);
    if (reason == 0) {
        cli_link_send(&link, OP_LOGOUT, NULL, 0);
    }
    cli_link_stop(&link);
    app_destroy(&app);
    if (reason != 0) {
        const char *t = cli_error_text(reason);
        fprintf(stderr, "Disconnected from server: %s\n",
                t != NULL ? t : "Network error");
        return EXIT_NETWORK;
    }
    return EXIT_OKAY;
}

static int run_login(CliConn *c, const Options *o, const Credentials *cr) {
    uint32_t uid = 0;
    char name[CLI_USERNAME_MAX + 1];
    int code = report_result(
        c, o, cli_login(c, cr->account, cr->password, &uid, name, sizeof name));
    if (code != EXIT_OKAY) {
        return code;
    }
    /* Scripts (stdin or stdout not a terminal) only check the login. */
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        printf("Login succeeded: %s (user_id = %u)\n", name, (unsigned)uid);
        cli_logout(c);
        return EXIT_OKAY;
    }
    return run_chat(c, name);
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

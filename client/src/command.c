#define _POSIX_C_SOURCE 200809L

#include "command.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ARGS 3 /* one more than any command takes, to detect extras */

typedef struct {
    const char *name;
    CmdKind kind;
    int min_args;
    int max_args;
    const char *usage;
} CmdSpec;

static const CmdSpec SPECS[] = {
    {"/list",    CMD_LIST,    0, 1, "/list [關鍵字]"},
    {"/create",  CMD_CREATE,  1, 2, "/create <房名> [密碼]"},
    {"/join",    CMD_JOIN,    1, 2, "/join <room_id> [密碼]"},
    {"/leave",   CMD_LEAVE,   0, 0, "/leave"},
    {"/history", CMD_HISTORY, 0, 1, "/history [筆數]"},
    {"/help",    CMD_HELP,    0, 0, "/help"},
    {"/quit",    CMD_QUIT,    0, 0, "/quit"},
};

static const char HELP[] =
    "/list [關鍵字]            列出公開聊天室\n"
    "/create <房名> [密碼]     建立聊天室（給密碼即為私人房）\n"
    "/join <room_id> [密碼]    加入聊天室並切換過去\n"
    "/leave                    離開目前的聊天室\n"
    "/history [筆數]           重新載入目前聊天室的歷史（1–200）\n"
    "/help                     顯示指令說明\n"
    "/quit                     登出並離開\n"
    "其他文字                   發送到目前的聊天室\n"
    "//文字                     發送以 / 開頭的文字\n";

const char *cmd_help_text(void) {
    return HELP;
}

static void set_error(Command *out, const char *msg) {
    out->kind = CMD_ERROR;
    snprintf(out->error, sizeof out->error, "%s", msg);
}

static void usage_error(Command *out, const CmdSpec *spec) {
    out->kind = CMD_ERROR;
    snprintf(out->error, sizeof out->error, "用法：%s", spec->usage);
}

/* Copies s into dst (capacity max + 1). Returns 0, or -1 after setting a
 * "<label>過長" error. */
static int copy_arg(Command *out, char *dst, const char *s, size_t max,
                    const char *label) {
    size_t n = strlen(s);
    if (n > max) {
        out->kind = CMD_ERROR;
        snprintf(out->error, sizeof out->error, "%s過長（上限 %zu bytes）",
                 label, max);
        return -1;
    }
    memcpy(dst, s, n + 1);
    return 0;
}

/* Strict decimal in [lo, hi]: digits only, no sign or trailing junk. */
static int parse_num(const char *s, unsigned long long lo,
                     unsigned long long hi, uint32_t *out) {
    if (*s == '\0' || strspn(s, "0123456789") != strlen(s) || strlen(s) > 10) {
        return -1;
    }
    unsigned long long v = strtoull(s, NULL, 10);
    if (v < lo || v > hi) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

/* Tokenizes line in place and fills out. */
static void parse_command(char *line, Command *out) {
    char *save = NULL;
    char *name = strtok_r(line, " \t", &save);
    char *args[MAX_ARGS];
    int argc = 0;
    char *tok;
    while (argc < MAX_ARGS && (tok = strtok_r(NULL, " \t", &save)) != NULL) {
        args[argc++] = tok;
    }

    const CmdSpec *spec = NULL;
    for (size_t i = 0; i < sizeof SPECS / sizeof SPECS[0]; ++i) {
        if (strcmp(name, SPECS[i].name) == 0) {
            spec = &SPECS[i];
            break;
        }
    }
    if (spec == NULL) {
        out->kind = CMD_ERROR;
        snprintf(out->error, sizeof out->error,
                 "未知指令：%.64s（輸入 /help 查看指令）", name);
        return;
    }
    if (argc < spec->min_args || argc > spec->max_args) {
        usage_error(out, spec);
        return;
    }

    out->kind = spec->kind;
    switch (spec->kind) {
    case CMD_LIST:
        if (argc == 1) {
            copy_arg(out, out->text, args[0], CLI_KEYWORD_MAX, "關鍵字");
        }
        break;
    case CMD_CREATE:
        if (copy_arg(out, out->text, args[0], CLI_ROOM_NAME_MAX, "房名") == 0 &&
            argc == 2) {
            copy_arg(out, out->password, args[1], CLI_ROOM_PASS_MAX, "密碼");
        }
        break;
    case CMD_JOIN:
        if (parse_num(args[0], 1, 0xFFFFFFFFULL, &out->number) != 0) {
            usage_error(out, spec);
        } else if (argc == 2) {
            copy_arg(out, out->password, args[1], CLI_ROOM_PASS_MAX, "密碼");
        }
        break;
    case CMD_HISTORY:
        if (argc == 1 &&
            parse_num(args[0], 1, CLI_HISTORY_MAX, &out->number) != 0) {
            usage_error(out, spec);
        }
        break;
    default:
        break; /* LEAVE / HELP / QUIT take no arguments */
    }
}

void cmd_parse(const char *line, Command *out) {
    memset(out, 0, sizeof *out);
    out->kind = CMD_EMPTY;
    if (line == NULL) {
        return;
    }

    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
        --n;
    }
    if (n == 0 || strspn(line, " \t") >= n) {
        return; /* empty or blank */
    }

    /* "//text" escapes a leading slash; anything else without "/" is
     * plain chat. */
    int is_cmd = line[0] == '/' && !(n >= 2 && line[1] == '/');
    const char *body = (line[0] == '/' && !is_cmd) ? line + 1 : line;
    size_t body_len = n - (size_t)(body - line);
    if (body_len > CLI_CONTENT_MAX) {
        set_error(out, is_cmd ? "指令過長" : "訊息過長（上限 4096 bytes）");
        return;
    }

    if (!is_cmd) {
        out->kind = CMD_SAY;
        memcpy(out->text, body, body_len);
        out->text[body_len] = '\0';
        return;
    }

    char trimmed[CLI_CONTENT_MAX + 1];
    memcpy(trimmed, line, n);
    trimmed[n] = '\0';
    parse_command(trimmed, out);
}

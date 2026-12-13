#include "command.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Command g_cmd; /* ~4.3 KiB: keep it off the stack */

static const Command *parse(const char *line) {
    cmd_parse(line, &g_cmd);
    return &g_cmd;
}

static void expect_error(const char *line, const char *fragment) {
    const Command *c = parse(line);
    assert(c->kind == CMD_ERROR);
    assert(strstr(c->error, fragment) != NULL);
}

static void test_say(void) {
    const Command *c = parse("hello world");
    assert(c->kind == CMD_SAY && strcmp(c->text, "hello world") == 0);

    c = parse("  indented  \r\n"); /* only the line ending is stripped */
    assert(c->kind == CMD_SAY && strcmp(c->text, "  indented  ") == 0);

    c = parse("//not a command");
    assert(c->kind == CMD_SAY && strcmp(c->text, "/not a command") == 0);

    c = parse("你好");
    assert(c->kind == CMD_SAY && strcmp(c->text, "你好") == 0);
}

static void test_empty(void) {
    assert(parse(NULL)->kind == CMD_EMPTY);
    assert(parse("")->kind == CMD_EMPTY);
    assert(parse("   \t ")->kind == CMD_EMPTY);
    assert(parse("\n")->kind == CMD_EMPTY);
}

static void test_say_length(void) {
    char *line = malloc(4098);
    assert(line != NULL);
    memset(line, 'a', 4096);
    line[4096] = '\0';
    const Command *c = parse(line);
    assert(c->kind == CMD_SAY && strlen(c->text) == 4096);

    line[4096] = 'a';
    line[4097] = '\0';
    expect_error(line, "訊息過長（上限 4096 bytes）");
    free(line);
}

static void test_list(void) {
    const Command *c = parse("/list");
    assert(c->kind == CMD_LIST && c->text[0] == '\0');
    c = parse("/list lob");
    assert(c->kind == CMD_LIST && strcmp(c->text, "lob") == 0);
    expect_error("/list a b", "用法：/list");

    char line[80] = "/list ";
    memset(line + 6, 'k', 65);
    line[71] = '\0';
    expect_error(line, "關鍵字過長（上限 64 bytes）");
}

static void test_create(void) {
    const Command *c = parse("/create lobby");
    assert(c->kind == CMD_CREATE && strcmp(c->text, "lobby") == 0);
    assert(c->password[0] == '\0');

    c = parse("/create vip  secret\n"); /* repeated spaces separate too */
    assert(c->kind == CMD_CREATE && strcmp(c->text, "vip") == 0);
    assert(strcmp(c->password, "secret") == 0);

    expect_error("/create", "用法：/create");
    expect_error("/create a b c", "用法：/create");

    char line[160] = "/create ";
    memset(line + 8, 'n', 65);
    line[73] = '\0';
    expect_error(line, "房名過長（上限 64 bytes）");

    char pw[160] = "/create r ";
    memset(pw + 10, 'p', 129);
    pw[139] = '\0';
    expect_error(pw, "密碼過長（上限 128 bytes）");
}

static void test_join(void) {
    const Command *c = parse("/join 7");
    assert(c->kind == CMD_JOIN && c->number == 7 && c->password[0] == '\0');
    c = parse("/join\t4294967295 pw");
    assert(c->kind == CMD_JOIN && c->number == 4294967295U);
    assert(strcmp(c->password, "pw") == 0);

    expect_error("/join", "用法：/join");
    expect_error("/join 0", "用法：/join");
    expect_error("/join 4294967296", "用法：/join");
    expect_error("/join abc", "用法：/join");
    expect_error("/join 7x", "用法：/join");
    expect_error("/join -1", "用法：/join");
    expect_error("/join 1 2 3", "用法：/join");
}

static void test_history(void) {
    const Command *c = parse("/history");
    assert(c->kind == CMD_HISTORY && c->number == 0);
    c = parse("/history 200");
    assert(c->kind == CMD_HISTORY && c->number == 200);
    c = parse("/history 1");
    assert(c->kind == CMD_HISTORY && c->number == 1);
    expect_error("/history 0", "用法：/history");
    expect_error("/history 201", "用法：/history");
    expect_error("/history x", "用法：/history");
    expect_error("/history 1 2", "用法：/history");
}

static void test_no_arg_commands(void) {
    assert(parse("/leave")->kind == CMD_LEAVE);
    assert(parse("/help")->kind == CMD_HELP);
    assert(parse("/quit\r\n")->kind == CMD_QUIT);
    expect_error("/leave now", "用法：/leave");
    expect_error("/quit x", "用法：/quit");
    expect_error("/help me", "用法：/help");
}

static void test_unknown(void) {
    expect_error("/foo bar", "未知指令：/foo（輸入 /help 查看指令）");
    expect_error("/", "未知指令：/（輸入 /help 查看指令）");
    expect_error("/LIST", "未知指令：/LIST");
}

static void test_fields_reset(void) {
    /* a previous parse must not leak into the next one */
    parse("/create vip secret");
    const Command *c = parse("/leave");
    assert(c->kind == CMD_LEAVE);
    assert(c->text[0] == '\0' && c->password[0] == '\0' && c->number == 0);
    assert(c->error[0] == '\0');
}

static void test_help_text(void) {
    const char *h = cmd_help_text();
    const char *cmds[] = {"/list", "/create", "/join", "/leave",
                          "/history", "/help", "/quit", "//"};
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; ++i) {
        assert(strstr(h, cmds[i]) != NULL);
    }
}

int main(void) {
    test_say();
    test_empty();
    test_say_length();
    test_list();
    test_create();
    test_join();
    test_history();
    test_no_arg_commands();
    test_unknown();
    test_fields_reset();
    test_help_text();
    printf("test_command: all tests passed\n");
    return 0;
}

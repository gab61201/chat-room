#define _POSIX_C_SOURCE 200809L

#include "log.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Captures one log line into buf, returns captured length. */
static size_t capture(char *buf, size_t cap, void fn(void)) {
    FILE *stream = fmemopen(buf, cap, "w");
    assert(stream != NULL);
    assert(log_init(stream, LOG_DEBUG) == 0);

    fn();

    assert(fflush(stream) == 0);
    size_t len = ftell(stream);
    fclose(stream);
    buf[len] = '\0';
    return len;
}

static void emit_info(void)  { log_msg(LOG_INFO, "hello %s", "world"); }

static void test_output_format(void) {
    char buf[256];
    size_t len = capture(buf, sizeof(buf) - 1, emit_info);

    assert(len > 0);
    /* 時間戳格式：YYYY-MM-DD HH:MM:SS */
    assert(buf[4] == '-' && buf[7] == '-' && buf[10] == ' ');
    assert(buf[13] == ':' && buf[16] == ':');
    /* 等級標籤與訊息內容 */
    assert(strstr(buf, "[INFO ]") != NULL);
    assert(strstr(buf, "hello world") != NULL);
    /* 單行結尾 */
    assert(buf[len - 1] == '\n');
    assert(strchr(buf, '\n') == buf + len - 1);
}

static void test_level_filtering(void) {
    char buf[256];
    FILE *stream = fmemopen(buf, sizeof(buf) - 1, "w");
    assert(stream != NULL);
    assert(log_init(stream, LOG_WARN) == 0);

    log_msg(LOG_DEBUG, "should not appear");
    log_msg(LOG_INFO, "should not appear either");
    fflush(stream);
    assert(ftell(stream) == 0); /* 低於 min_level 完全不輸出 */

    log_msg(LOG_WARN, "warn appears");
    log_msg(LOG_ERROR, "error appears");
    fflush(stream);
    size_t len = ftell(stream);
    assert(strstr(buf, "warn appears") != NULL);
    assert(strstr(buf, "error appears") != NULL);
    assert(len > 0);
    fclose(stream);
}

static void test_set_level(void) {
    char buf[256];
    FILE *stream = fmemopen(buf, sizeof(buf) - 1, "w");
    assert(stream != NULL);
    assert(log_init(stream, LOG_ERROR) == 0);
    assert(log_set_level(LOG_INFO) == 0);

    log_msg(LOG_INFO, "now visible");
    fflush(stream);
    assert(strstr(buf, "now visible") != NULL);

    assert(log_set_level(LOG_ERROR) == 0);
    long len_before = ftell(stream);
    log_msg(LOG_INFO, "hidden again");
    fflush(stream);
    assert(ftell(stream) == len_before);
    fclose(stream);
}

static void test_invalid_args(void) {
    char buf[256];

    /* fmt 為 NULL：不輸出、不崩潰 */
    FILE *stream = fmemopen(buf, sizeof(buf) - 1, "w");
    assert(stream != NULL);
    assert(log_init(stream, LOG_DEBUG) == 0);
    log_msg(LOG_INFO, NULL);
    fflush(stream);
    assert(ftell(stream) == 0);

    /* 非法等級：不輸出 */
    log_msg((LogLevel)99, "bad level");
    log_msg((LogLevel)-1, "bad level");
    fflush(stream);
    assert(ftell(stream) == 0);
    fclose(stream);

    /* 非法 min_level：log_init 回傳錯誤 */
    assert(log_init(stderr, (LogLevel)99) != 0);
    assert(log_set_level((LogLevel)99) != 0);
}

static void test_default_stderr(void) {
    /* stream 為 NULL 時預設 stderr，只驗證不崩潰且回傳成功 */
    assert(log_init(NULL, LOG_INFO) == 0);
    log_msg(LOG_INFO, "default stream does not crash");
}

static void test_parse_level(void) {
    LogLevel lv = LOG_ERROR;
    assert(log_parse_level("debug", &lv) == 0 && lv == LOG_DEBUG);
    assert(log_parse_level("INFO", &lv) == 0 && lv == LOG_INFO);
    assert(log_parse_level("Warn", &lv) == 0 && lv == LOG_WARN);
    assert(log_parse_level("ERROR", &lv) == 0 && lv == LOG_ERROR);

    lv = LOG_INFO;
    assert(log_parse_level("trace", &lv) == -1 && lv == LOG_INFO);
    assert(log_parse_level("", &lv) == -1 && lv == LOG_INFO);
    assert(log_parse_level(NULL, &lv) == -1 && lv == LOG_INFO);
    assert(log_parse_level("debug", NULL) == -1);
}

static void test_compile_time_debug(void) {
    char buf[256];
    FILE *stream = fmemopen(buf, sizeof(buf) - 1, "w");
    assert(stream != NULL);
    assert(log_init(stream, LOG_DEBUG) == 0);

    int side_effect = 0;
    LOG_DEBUG_MSG("macro debug %d", ++side_effect);
    log_msg(LOG_DEBUG, "direct debug");
    fflush(stream);
    size_t len = ftell(stream);
    buf[len] = '\0';

#if LOG_COMPILE_DEBUG
    assert(log_debug_compiled() == 1);
    assert(side_effect == 1);
    assert(strstr(buf, "macro debug 1") != NULL);
    assert(strstr(buf, "direct debug") != NULL);
#else
    assert(log_debug_compiled() == 0);
    assert(side_effect == 0);
    assert(len == 0);
#endif
    fclose(stream);
}

int main(void) {
    test_output_format();
    test_level_filtering();
    test_set_level();
    test_invalid_args();
    test_default_stderr();
    test_parse_level();
    test_compile_time_debug();
    printf("All log tests passed.\n");
    return 0;
}
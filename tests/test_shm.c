#define _POSIX_C_SOURCE 200809L

#include "shm.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_NAME "/chat_shm_test"

/* --- helpers --- */

static uint64_t now_ms(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

static void cleanup(const char *name) {
    shm_destroy(name);
}

/* --- lifecycle --- */

static void test_create_zeroes_state(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 16, &shm) == SHM_OK);

    assert(shm->online_users == 0);
    assert(shm->total_rooms == 0);
    assert(shm->total_requests == 0);
    assert(shm->account_cap == 16);
    for (uint32_t i = 0; i < shm->account_cap; i++) {
        assert(shm->accounts[i].fail_count == 0);
        assert(shm->accounts[i].block_until_ms == 0);
    }

    shm_detach(shm);
    cleanup(TEST_NAME);
}

static void test_attach_sees_same_state(void) {
    shm_global_t *creator = NULL;
    assert(shm_create(TEST_NAME, 8, &creator) == SHM_OK);

    shm_inc_requests(creator);
    shm_inc_requests(creator);
    shm_inc_requests(creator);

    shm_global_t *attacher = NULL;
    assert(shm_attach(TEST_NAME, &attacher) == SHM_OK);
    assert(attacher->total_requests == 3);
    assert(attacher->account_cap == 8);

    shm_detach(attacher);
    shm_detach(creator);
    cleanup(TEST_NAME);
}

static void test_create_fails_when_exists(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    shm_global_t *again = NULL;
    assert(shm_create(TEST_NAME, 4, &again) == SHM_ERR_IO);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

static void test_attach_missing_fails(void) {
    shm_global_t *shm = NULL;
    assert(shm_attach("/chat_shm_not_exists", &shm) == SHM_ERR_IO);
    assert(shm == NULL);
}

static void test_bad_args(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(NULL, 4, &shm) == SHM_ERR_ARG);
    assert(shm_create(TEST_NAME, 4, NULL) == SHM_ERR_ARG);
    assert(shm_attach(NULL, &shm) == SHM_ERR_ARG);
    assert(shm_attach(TEST_NAME, NULL) == SHM_ERR_ARG);
}

/* --- counters --- */

static void test_requests_counter(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    for (int i = 0; i < 100; i++)
        shm_inc_requests(shm);
    assert(shm->total_requests == 100);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

static void test_online_counter(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    assert(shm_online_add(shm) == SHM_OK);
    assert(shm_online_add(shm) == SHM_OK);
    assert(shm->online_users == 2);

    assert(shm_online_sub(shm) == SHM_OK);
    assert(shm->online_users == 1);

    assert(shm_online_sub(shm) == SHM_OK);
    assert(shm_online_sub(shm) == SHM_ERR_UNDERFLOW);
    assert(shm->online_users == 0);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

/* --- block table --- */

static void test_record_login_fail_threshold(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    for (uint32_t i = 1; i < SHM_BLOCK_THRESHOLD; i++)
        assert(shm_record_login_fail(shm, 2) == (int)i);

    /* 第 5 次達標：封鎖生效 */
    assert(shm_record_login_fail(shm, 2) == SHM_BLOCK_THRESHOLD);
    assert(shm_is_blocked(shm, 2) == 1);

    /* 其他帳號不受影響 */
    assert(shm_is_blocked(shm, 3) == 0);
    assert(shm_record_login_fail(shm, 3) == 1);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

static void test_block_table_range(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    assert(shm_record_login_fail(shm, 4) == SHM_ERR_RANGE);
    assert(shm_is_blocked(shm, 99) == SHM_ERR_RANGE);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

static void test_clear_login_fail(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    for (uint32_t i = 0; i < SHM_BLOCK_THRESHOLD; i++)
        shm_record_login_fail(shm, 1);
    assert(shm_is_blocked(shm, 1) == 1);

    shm_clear_login_fail(shm, 1);
    assert(shm_is_blocked(shm, 1) == 0);
    assert(shm->accounts[1].fail_count == 0);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

/* Expired block auto-clears. To avoid waiting 60 real seconds, drive the
 * check with the same threshold constant semantics: we cannot shrink the
 * constant, so we verify expiry via a direct clock-judged path — the test
 * manually forges an already-expired block_until_ms in the past. */
static void test_expired_block_clears(void) {
    shm_global_t *shm = NULL;
    assert(shm_create(TEST_NAME, 4, &shm) == SHM_OK);

    shm->accounts[0].fail_count = SHM_BLOCK_THRESHOLD;
    shm->accounts[0].block_until_ms = now_ms() - 1; /* already expired */

    assert(shm_is_blocked(shm, 0) == 0);
    assert(shm->accounts[0].fail_count == 0);
    assert(shm->accounts[0].block_until_ms == 0);

    shm_detach(shm);
    cleanup(TEST_NAME);
}

/* --- cross-process visibility (fork) --- */

/* Child attaches the same shm, increments counters and records a login
 * failure; parent must observe the change. */
static void test_cross_process_visibility(void) {
    shm_global_t *parent = NULL;
    assert(shm_create(TEST_NAME, 8, &parent) == SHM_OK);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        shm_global_t *child = NULL;
        int rc = shm_attach(TEST_NAME, &child);
        if (rc != SHM_OK)
            _exit(1);
        shm_online_add(child);
        shm_inc_requests(child);
        shm_record_login_fail(child, 7);
        shm_record_login_fail(child, 7);
        shm_record_login_fail(child, 7);
        shm_record_login_fail(child, 7);
        shm_record_login_fail(child, 7);
        _exit(0);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    assert(parent->online_users == 1);
    assert(parent->total_requests == 1);
    assert(shm_is_blocked(parent, 7) == 1);
    assert(parent->accounts[7].fail_count == SHM_BLOCK_THRESHOLD);

    shm_detach(parent);
    cleanup(TEST_NAME);
}

int main(void) {
    test_create_zeroes_state();
    test_attach_sees_same_state();
    test_create_fails_when_exists();
    test_attach_missing_fails();
    test_bad_args();
    test_requests_counter();
    test_online_counter();
    test_record_login_fail_threshold();
    test_block_table_range();
    test_clear_login_fail();
    test_expired_block_clears();
    test_cross_process_visibility();

    printf("test_shm: all tests passed\n");
    return 0;
}
#define _POSIX_C_SOURCE 200809L

#include "session.h"

#include <assert.h>
#include <stdio.h>

/* --- helpers --- */

static session_table_t fresh_table(uint32_t cap, uint32_t max_rooms) {
    session_table_t t;
    assert(session_table_init(&t, cap, max_rooms) == SESS_OK);
    return t;
}

/* --- lifecycle --- */

static void test_init_empty_table(void) {
    session_table_t t = fresh_table(8, 4);

    assert(t.cap == 8);
    assert(t.max_rooms == 4);
    assert(t.count == 0);
    for (uint32_t i = 0; i < t.cap; i++) {
        assert(session_get(&t, i)->fd == -1);
    }

    session_table_destroy(&t);
}

static void test_init_rejects_bad_args(void) {
    session_table_t t;
    t.slots = NULL;

    /* NULL table */
    assert(session_table_init(NULL, 8, 4) == SESS_ERR_ARG);
    /* zero capacity / zero rooms */
    assert(session_table_init(&t, 0, 4) == SESS_ERR_ARG);
    assert(session_table_init(&t, 8, 0) == SESS_ERR_ARG);
    assert(t.slots == NULL); /* nothing allocated on failure */
}

static void test_destroy_uninitialized_is_noop(void) {
    session_table_t t = {0};
    session_table_destroy(&t); /* must not crash */
}

/* --- add / find --- */

static void test_add_returns_increasing_indices_and_initial_state(void) {
    session_table_t t = fresh_table(4, 2);
    uint64_t now = 1000;

    int i0 = session_add(&t, 10, now);
    int i1 = session_add(&t, 11, now);
    assert(i0 == 0);
    assert(i1 == 1);
    assert(t.count == 2);

    session_t *s = session_get(&t, (uint32_t)i1);
    assert(s->fd == 11);
    assert(s->user_id == 0);       /* not logged in */
    assert(s->last_recv_ms == now);
    assert(s->pending_ping == 0);
    assert(s->room_count == 0);

    session_table_destroy(&t);
}

static void test_add_rejects_bad_fd_and_full_table(void) {
    session_table_t t = fresh_table(2, 2);

    assert(session_add(&t, -1, 0) == SESS_ERR_ARG);
    assert(t.count == 0);

    assert(session_add(&t, 10, 0) == 0);
    assert(session_add(&t, 11, 0) == 1);
    assert(session_add(&t, 12, 0) == SESS_ERR_FULL);
    assert(t.count == 2); /* full table unchanged */

    session_table_destroy(&t);
}

static void test_find_fd(void) {
    session_table_t t = fresh_table(4, 2);

    int idx = session_add(&t, 42, 0);
    assert(session_find_fd(&t, 42) == idx);
    assert(session_find_fd(&t, 43) == SESS_ERR_NOT_FOUND);
    assert(session_find_fd(NULL, 42) == SESS_ERR_ARG);

    session_table_destroy(&t);
}

static void test_session_get(void) {
    session_table_t t = fresh_table(4, 2);

    assert(session_get(&t, 0)->fd == -1); /* empty slot */
    assert(session_get(&t, 4) == NULL);   /* out of range */
    assert(session_get(NULL, 0) == NULL);

    session_table_destroy(&t);
}

/* --- remove --- */

static void test_remove_fd(void) {
    session_table_t t = fresh_table(4, 2);

    int idx = session_add(&t, 7, 0);
    session_set_user(session_get(&t, (uint32_t)idx), 99);
    assert(session_remove_fd(&t, 7) == SESS_OK);
    assert(t.count == 0);
    assert(session_get(&t, (uint32_t)idx)->fd == -1);
    assert(session_remove_fd(&t, 7) == SESS_ERR_NOT_FOUND);

    session_table_destroy(&t);
}

static void test_removed_slot_is_reusable(void) {
    session_table_t t = fresh_table(2, 2);

    assert(session_add(&t, 10, 0) == 0);
    assert(session_add(&t, 11, 0) == 1);
    assert(session_remove_fd(&t, 10) == SESS_OK);

    /* table was full; after removal one slot must be free again */
    int idx = session_add(&t, 12, 500);
    assert(idx == 0);
    assert(session_get(&t, (uint32_t)idx)->fd == 12);
    assert(t.count == 2);

    session_table_destroy(&t);
}

/* --- state updates --- */

static void test_touch_records_liveness(void) {
    session_table_t t = fresh_table(4, 2);

    int idx = session_add(&t, 5, 100);
    session_t *s = session_get(&t, (uint32_t)idx);
    s->pending_ping = 2;
    s->last_recv_ms = 100;

    session_touch(s, 250);
    assert(s->last_recv_ms == 250);
    assert(s->pending_ping == 0);

    session_table_destroy(&t);
}

static void test_set_user(void) {
    session_table_t t = fresh_table(4, 2);

    int idx = session_add(&t, 5, 0);
    session_t *s = session_get(&t, (uint32_t)idx);
    session_set_user(s, 7);
    assert(s->user_id == 7);

    session_table_destroy(&t);
}

/* --- room membership --- */

static void test_join_and_leave_room(void) {
    session_table_t t = fresh_table(4, 2);

    int idx = session_add(&t, 5, 0);
    session_t *s = session_get(&t, (uint32_t)idx);

    assert(session_join_room(s, 1) == SESS_OK);
    assert(session_join_room(s, 2) == SESS_OK);
    assert(s->room_count == 2);
    assert(session_join_room(s, 3) == SESS_ERR_FULL); /* max_rooms = 2 */

    assert(session_leave_room(s, 1) == SESS_OK);
    assert(s->room_count == 1);
    assert(session_leave_room(s, 1) == SESS_ERR_NOT_FOUND);

    session_table_destroy(&t);
}

static void test_join_room_is_idempotent(void) {
    session_table_t t = fresh_table(4, 2);

    int idx = session_add(&t, 5, 0);
    session_t *s = session_get(&t, (uint32_t)idx);

    assert(session_join_room(s, 9) == SESS_OK);
    assert(session_join_room(s, 9) == SESS_OK); /* duplicate: no-op */
    assert(s->room_count == 1);

    session_table_destroy(&t);
}

/* --- main --- */

int main(void) {
    test_init_empty_table();
    test_init_rejects_bad_args();
    test_destroy_uninitialized_is_noop();
    test_add_returns_increasing_indices_and_initial_state();
    test_add_rejects_bad_fd_and_full_table();
    test_find_fd();
    test_session_get();
    test_remove_fd();
    test_removed_slot_is_reusable();
    test_touch_records_liveness();
    test_set_user();
    test_join_and_leave_room();
    test_join_room_is_idempotent();

    printf("test_session: all tests passed\n");
    return 0;
}
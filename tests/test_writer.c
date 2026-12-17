#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "writer.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TEST_DB "./build/test_writer.tmp.db"

/* --- fixture: SEQPACKET pair + Writer thread + a second read connection --- */

typedef struct {
    int tx;          /* sender end (what Workers hold) */
    int rx;          /* Writer end */
    Db *wdb;         /* the Writer's connection */
    Db *rdb;         /* the test's reader connection */
    Writer w;
    pthread_t tid;
    int run_rc;
} Fix;

static void rm_db(void) {
    unlink(TEST_DB);
    unlink(TEST_DB "-wal");
    unlink(TEST_DB "-shm");
}

static void *runner(void *arg) {
    Fix *f = (Fix *)arg;
    f->run_rc = writer_run(&f->w);
    return NULL;
}

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static uint32_t seed_user(Db *db) {
    uint32_t id = 0;
    assert(db_register_user(db, "alice", "pw", "Alice", &id) == DB_OK);
    return id;
}

/* batch_max / flush_ms as given; the thread is NOT started yet. */
static void fix_open(Fix *f, uint32_t batch_max, uint32_t flush_ms) {
    rm_db();
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    f->tx = sv[0];
    f->rx = sv[1];
    assert(db_open(TEST_DB, &f->wdb) == DB_OK);
    assert(db_init_schema(f->wdb) == DB_OK);
    assert(db_open(TEST_DB, &f->rdb) == DB_OK);
    assert(writer_init(&f->w, f->rx, f->wdb, batch_max, flush_ms) == WRITER_OK);
}

static void fix_start(Fix *f) {
    assert(pthread_create(&f->tid, NULL, runner, f) == 0);
}

/* Close the sender end (EOF for the Writer) and wait for the loop. */
static void fix_finish(Fix *f) {
    if (f->tx >= 0) {
        close(f->tx);
        f->tx = -1;
    }
    pthread_join(f->tid, NULL);
}

static void fix_close(Fix *f) {
    if (f->tx >= 0) close(f->tx);
    close(f->rx);
    db_close(f->wdb);
    db_close(f->rdb);
    rm_db();
}

static size_t history_count(Fix *f, uint32_t room) {
    static DbHistoryMsg out[DB_HISTORY_MAX];
    size_t n = 0;
    assert(db_load_history(f->rdb, room, DB_HISTORY_MAX, out, &n) == DB_OK);
    return n;
}

/* Poll until `want` messages are visible in the room (up to ~2 s). */
static int wait_visible(Fix *f, uint32_t room, size_t want) {
    for (int i = 0; i < 400; i++) {
        if (history_count(f, room) == want) return 1;
        nap_ms(5);
    }
    return 0;
}

static void send_msg(Fix *f, uint32_t room, uint32_t sender, uint64_t ts,
                     const char *text) {
    DbMessage m = {room, sender, ts, text, (uint32_t)strlen(text)};
    assert(writer_send(f->tx, &m) == WRITER_OK);
}

/* --- tests --- */

static void test_flush_when_batch_full(void) {
    Fix f;
    fix_open(&f, 3, 60000); /* timer effectively off */
    uint32_t u = seed_user(f.wdb);
    fix_start(&f);

    send_msg(&f, 1, u, 1, "a");
    send_msg(&f, 1, u, 2, "b");
    nap_ms(100);
    assert(history_count(&f, 1) == 0); /* batch not full, timer far away */
    send_msg(&f, 1, u, 3, "c");
    assert(wait_visible(&f, 1, 3));    /* full batch commits immediately */

    fix_finish(&f);
    assert(f.run_rc == WRITER_OK);
    assert(f.w.flushed_batches == 1 && f.w.flushed_msgs == 3);
    fix_close(&f);
}

static void test_flush_on_timer(void) {
    Fix f;
    fix_open(&f, 100, 50);
    uint32_t u = seed_user(f.wdb);
    fix_start(&f);

    send_msg(&f, 1, u, 1, "a");
    send_msg(&f, 1, u, 2, "b");
    assert(wait_visible(&f, 1, 2)); /* committed by the flush window */

    fix_finish(&f);
    assert(f.run_rc == WRITER_OK);
    assert(f.w.flushed_batches == 1 && f.w.flushed_msgs == 2);
    fix_close(&f);
}

static void test_eof_drains_remaining(void) {
    Fix f;
    fix_open(&f, 100, 60000); /* neither limit can fire */
    uint32_t u = seed_user(f.wdb);
    fix_start(&f);

    for (uint64_t i = 1; i <= 5; i++) {
        send_msg(&f, 1, u, i, "m");
    }
    nap_ms(100);
    assert(history_count(&f, 1) == 0); /* still queued in the batch */

    fix_finish(&f); /* EOF -> flush the rest, then return */
    assert(f.run_rc == WRITER_OK);
    assert(history_count(&f, 1) == 5);
    assert(f.w.flushed_msgs == 5 && f.w.dropped_msgs == 0);
    fix_close(&f);
}

static void test_multiple_batches_keep_order(void) {
    Fix f;
    fix_open(&f, 4, 60000);
    uint32_t u = seed_user(f.wdb);
    fix_start(&f);

    char text[32];
    for (uint64_t i = 1; i <= 10; i++) {
        snprintf(text, sizeof(text), "m%02lu", (unsigned long)i);
        send_msg(&f, 1, u, i, text);
    }
    fix_finish(&f);
    assert(f.run_rc == WRITER_OK);
    assert(f.w.flushed_msgs == 10);
    assert(f.w.flushed_batches == 3); /* 4 + 4 + 2 (EOF) */

    static DbHistoryMsg out[DB_HISTORY_MAX];
    size_t n = 0;
    assert(db_load_history(f.rdb, 1, 50, out, &n) == DB_OK && n == 10);
    for (size_t i = 0; i < n; i++) {
        snprintf(text, sizeof(text), "m%02zu", i + 1);
        assert(strcmp(out[i].content, text) == 0);
        assert(strcmp(out[i].sender_name, "Alice") == 0);
    }
    fix_close(&f);
}

static void test_malformed_datagrams_dropped(void) {
    Fix f;
    fix_open(&f, 100, 60000);
    uint32_t u = seed_user(f.wdb);
    fix_start(&f);

    send_msg(&f, 1, u, 1, "good-1");

    uint8_t junk[64];
    memset(junk, 0, sizeof(junk));
    /* too short for a header */
    assert(send(f.tx, junk, 5, 0) == 5);

    /* header says 4 content bytes but 2 follow */
    WriterMsgHeader h = {1, u, 2, 4, 0};
    uint8_t buf[sizeof(h) + 8];
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), "ab", 2);
    assert(send(f.tx, buf, sizeof(h) + 2, 0) == (ssize_t)(sizeof(h) + 2));

    /* content_len 0 */
    WriterMsgHeader z = {1, u, 3, 0, 0};
    assert(send(f.tx, &z, sizeof(z), 0) == (ssize_t)sizeof(z));

    /* room_id 0 */
    WriterMsgHeader r0 = {0, u, 4, 1, 0};
    memcpy(buf, &r0, sizeof(r0));
    buf[sizeof(r0)] = 'x';
    assert(send(f.tx, buf, sizeof(r0) + 1, 0) == (ssize_t)(sizeof(r0) + 1));

    send_msg(&f, 1, u, 5, "good-2");

    fix_finish(&f);
    assert(f.run_rc == WRITER_OK);
    assert(f.w.flushed_msgs == 2);
    assert(f.w.dropped_msgs == 4);
    assert(history_count(&f, 1) == 2);
    fix_close(&f);
}

static void test_backpressure_when_full(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    static char big[DB_MSG_CONTENT_MAX];
    memset(big, 'x', sizeof(big));
    DbMessage m = {1, 1, 1, big, DB_MSG_CONTENT_MAX};

    /* nobody reads: the buffer must fill up, and sending must never block */
    int rc = WRITER_OK, sent = 0;
    for (int i = 0; i < 100000 && rc == WRITER_OK; i++) {
        rc = writer_send(sv[0], &m);
        if (rc == WRITER_OK) sent++;
    }
    assert(rc == WRITER_ERR_FULL);
    assert(sent > 0);
    close(sv[0]);
    close(sv[1]);
}

static void test_arg_checks(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    Db *db = NULL;
    rm_db();
    assert(db_open(TEST_DB, &db) == DB_OK);
    Writer w;

    assert(writer_init(NULL, sv[1], db, 0, 0) == WRITER_ERR_ARG);
    assert(writer_init(&w, -1, db, 0, 0) == WRITER_ERR_ARG);
    assert(writer_init(&w, sv[1], NULL, 0, 0) == WRITER_ERR_ARG);
    assert(writer_init(&w, sv[1], db, 0, 0) == WRITER_OK);
    assert(w.batch_max == WRITER_BATCH_MAX_DEFAULT);
    assert(w.flush_ms == WRITER_FLUSH_MS_DEFAULT);
    assert(writer_run(NULL) == WRITER_ERR_ARG);

    static char big[DB_MSG_CONTENT_MAX + 1];
    memset(big, 'x', sizeof(big));
    DbMessage ok = {1, 1, 1, "hi", 2};
    DbMessage bad = ok;
    assert(writer_send(-1, &ok) == WRITER_ERR_ARG);
    assert(writer_send(sv[0], NULL) == WRITER_ERR_ARG);
    bad.content = NULL;
    assert(writer_send(sv[0], &bad) == WRITER_ERR_ARG);
    bad = ok; bad.content_len = 0;
    assert(writer_send(sv[0], &bad) == WRITER_ERR_ARG);
    bad = ok; bad.content = big; bad.content_len = DB_MSG_CONTENT_MAX + 1;
    assert(writer_send(sv[0], &bad) == WRITER_ERR_ARG);
    bad = ok; bad.room_id = 0;
    assert(writer_send(sv[0], &bad) == WRITER_ERR_ARG);
    bad = ok; bad.sender_id = 0;
    assert(writer_send(sv[0], &bad) == WRITER_ERR_ARG);
    assert(writer_send(sv[0], &ok) == WRITER_OK);

    db_close(db);
    rm_db();
    close(sv[0]);
    close(sv[1]);
}

int main(void) {
    test_arg_checks();
    test_flush_when_batch_full();
    test_flush_on_timer();
    test_eof_drains_remaining();
    test_multiple_batches_keep_order();
    test_malformed_datagrams_dropped();
    test_backpressure_when_full();
    printf("test_writer: all tests passed\n");
    return 0;
}

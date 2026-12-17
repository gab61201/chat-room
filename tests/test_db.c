#define _GNU_SOURCE /* memmem in the plaintext-leak check */
#define _POSIX_C_SOURCE 200809L

#include "db.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TEST_DB "./build/test_db.tmp.db"

/* --- helpers --- */

static void rm_db(void) {
    unlink(TEST_DB);
    unlink(TEST_DB "-wal");
    unlink(TEST_DB "-shm");
}

static void with_db(int (*fn)(Db *)) {
    rm_db();
    Db *db = NULL;
    assert(db_open(TEST_DB, &db) == DB_OK);
    assert(db_init_schema(db) == DB_OK);
    int rc = fn(db);
    db_close(db);
    rm_db();
    assert(rc == 0);
}

/* --- open / schema --- */

static int t_open_creates_file_and_schema_is_idempotent(Db *db) {
    (void)db;
    assert(access(TEST_DB, F_OK) == 0);
    /* second call must be a no-op, not an error */
    assert(db_init_schema(db) == DB_OK);
    return 0;
}

static void test_open_and_schema(void) {
    rm_db();
    Db *db = NULL;
    assert(db_open(NULL, &db) == DB_ERR_ARG);
    assert(db_open(TEST_DB, NULL) == DB_ERR_ARG);
    assert(db == NULL);
    db_close(NULL); /* must not crash */

    with_db(t_open_creates_file_and_schema_is_idempotent);
}

/* --- register --- */

static int t_register_ok(Db *db) {
    uint32_t id1 = 0, id2 = 0;
    assert(db_register_user(db, "alice", "secret1", "Alice", &id1) == DB_OK);
    assert(id1 >= 1);
    assert(db_register_user(db, "bob", "secret2", "Bob", &id2) == DB_OK);
    assert(id2 == id1 + 1); /* AUTOINCREMENT */

    /* duplicate account */
    assert(db_register_user(db, "alice", "other", "Alice2", &(uint32_t){0})
           == DB_ERR_EXISTS);
    return 0;
}

static int t_register_rejects_bad_args(Db *db) {
    uint32_t id = 0;
    char long65[65];
    char long129[129];
    memset(long65, 'a', 64);
    long65[64] = '\0';
    memset(long129, 'b', 128);
    long129[128] = '\0';

    assert(db_register_user(NULL, "a", "b", "c", &id) == DB_ERR_ARG);
    assert(db_register_user(db, NULL, "b", "c", &id) == DB_ERR_ARG);
    assert(db_register_user(db, "a", NULL, "c", &id) == DB_ERR_ARG);
    assert(db_register_user(db, "a", "b", NULL, &id) == DB_ERR_ARG);
    assert(db_register_user(db, "a", "b", "c", NULL) == DB_ERR_ARG);
    assert(db_register_user(db, "", "b", "c", &id) == DB_ERR_ARG);
    assert(db_register_user(db, "a", "", "c", &id) == DB_ERR_ARG);
    assert(db_register_user(db, "a", "b", "", &id) == DB_ERR_ARG);
    /* boundary: 64-char account is legal; 65 is not */
    assert(db_register_user(db, long65, "b", "c", &id) == DB_OK);
    char long66[66];
    memset(long66, 'a', 65);
    long66[65] = '\0';
    assert(db_register_user(db, long66, "b", "c", &id) == DB_ERR_ARG);
    assert(db_register_user(db, long129, "b", "c", &id) == DB_ERR_ARG);
    return 0;
}

static void test_register(void) {
    with_db(t_register_ok);
    with_db(t_register_rejects_bad_args);
}

/* --- verify --- */

static int t_verify_ok(Db *db) {
    uint32_t reg_id = 0, ver_id = 0;
    assert(db_register_user(db, "carol", "pw-123", "Carol", &reg_id) == DB_OK);
    assert(db_verify_user(db, "carol", "pw-123", &ver_id) == DB_OK);
    assert(ver_id == reg_id);
    return 0;
}

static int t_verify_failures_indistinguishable(Db *db) {
    uint32_t reg_id = 0, ver_id = 0;
    assert(db_register_user(db, "dave", "pw-123", "Dave", &reg_id) == DB_OK);

    /* wrong password and missing account: identical outcome */
    assert(db_verify_user(db, "dave", "wrong", &ver_id) == DB_ERR_NOT_FOUND);
    assert(db_verify_user(db, "nobody", "pw-123", &ver_id) == DB_ERR_NOT_FOUND);

    /* bad args */
    assert(db_verify_user(NULL, "dave", "pw-123", &ver_id) == DB_ERR_ARG);
    assert(db_verify_user(db, "dave", NULL, &ver_id) == DB_ERR_ARG);
    assert(db_verify_user(db, "", "pw-123", &ver_id) == DB_ERR_ARG);
    assert(db_verify_user(db, "dave", "pw-123", NULL) == DB_ERR_ARG);
    return 0;
}

static void test_verify(void) {
    with_db(t_verify_ok);
    with_db(t_verify_failures_indistinguishable);
}

/* --- password not stored in plaintext --- */

static int file_contains(const char *path, const char *needle, size_t needle_len) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return -1; /* missing file */
    }
    /* stream the whole file: WAL pages with the row may sit beyond any
     * fixed prefix */
    char buf[512];
    size_t tail = 0; /* bytes of buf[0..tail) preceding buf */
    int found = 0;
    size_t n;
    while ((n = fread(buf + tail, 1, sizeof(buf) - tail, f)) > 0) {
        tail += n;
        char *hit = memmem(buf, tail, needle, needle_len);
        if (hit != NULL) {
            found = 1;
            break;
        }
        /* keep the last needle_len-1 bytes as overlap for the next chunk */
        if (tail >= needle_len) {
            memmove(buf, buf + tail - (needle_len - 1), needle_len - 1);
            tail = needle_len - 1;
        }
    }
    fclose(f);
    return found;
}

static int t_password_not_plaintext(Db *db) {
    assert(db_register_user(db, "erin", "s3cret-pw", "Erin",
                            &(uint32_t){0}) == DB_OK);
    /* WAL mode: committed rows may sit in the -wal file, so check both
     * (each probe returns 1 = found, 0 = not, -1 = file missing). */
    int plain_main = file_contains(TEST_DB, "s3cret-pw", 8);
    int plain_wal = file_contains(TEST_DB "-wal", "s3cret-pw", 8);
    assert(plain_main != 1 && plain_wal != 1); /* no plaintext anywhere */
    int hashed = (file_contains(TEST_DB, "$6$", 3) == 1) ||
                 (file_contains(TEST_DB "-wal", "$6$", 3) == 1);
    assert(hashed); /* crypt hash present instead */
    return 0;
}

static void test_password_not_plaintext(void) {
    with_db(t_password_not_plaintext);
}

/* --- get_username --- */

static int t_get_username(Db *db) {
    uint32_t id = 0;
    char out[64];
    assert(db_register_user(db, "frank", "pw", "Franklin", &id) == DB_OK);

    assert(db_get_username(db, id, out, sizeof(out)) == DB_OK);
    assert(strcmp(out, "Franklin") == 0);

    /* buffer too small: username is 8 chars + NUL */
    char small[8];
    assert(db_get_username(db, id, small, sizeof(small)) == DB_ERR_ARG);

    /* nonexistent id */
    assert(db_get_username(db, 999999, out, sizeof(out)) == DB_ERR_NOT_FOUND);

    /* bad args */
    assert(db_get_username(NULL, id, out, sizeof(out)) == DB_ERR_ARG);
    assert(db_get_username(db, id, NULL, sizeof(out)) == DB_ERR_ARG);
    return 0;
}

static void test_get_username(void) {
    with_db(t_get_username);
}

/* --- lookup user id (docs/dispatch.md §3.4 option A) --- */

static int t_lookup_user_id(Db *db) {
    uint32_t reg = 0, got = 0;
    assert(db_register_user(db, "hank", "pw", "Hank", &reg) == DB_OK);

    assert(db_lookup_user_id(db, "hank", &got) == DB_OK);
    assert(got == reg);

    assert(db_lookup_user_id(db, "nobody", &got) == DB_ERR_NOT_FOUND);

    /* bad args */
    assert(db_lookup_user_id(NULL, "hank", &got) == DB_ERR_ARG);
    assert(db_lookup_user_id(db, NULL, &got) == DB_ERR_ARG);
    assert(db_lookup_user_id(db, "", &got) == DB_ERR_ARG);
    assert(db_lookup_user_id(db, "hank", NULL) == DB_ERR_ARG);
    return 0;
}

static void test_lookup_user_id(void) {
    with_db(t_lookup_user_id);
}

/* --- rooms (docs/db.md 8.4) --- */

static int t_room_create(Db *db) {
    uint32_t id1 = 0, id2 = 0, id3 = 0;
    assert(db_create_room(db, "lobby", 0, NULL, &id1) == DB_OK);
    assert(id1 >= 1);
    assert(db_create_room(db, "random", 0, "", &id2) == DB_OK);
    assert(id2 == id1 + 1);
    /* a password on a public room is ignored */
    assert(db_create_room(db, "open", 0, "ignored", &id3) == DB_OK);

    /* duplicate name */
    assert(db_create_room(db, "lobby", 0, NULL, &id1) == DB_ERR_EXISTS);

    /* private room needs a password */
    assert(db_create_room(db, "vip", 1, NULL, &id1) == DB_ERR_ARG);
    assert(db_create_room(db, "vip", 1, "", &id1) == DB_ERR_ARG);
    assert(db_create_room(db, "vip", 1, "pw", &id1) == DB_OK);

    /* bad args */
    char big_name[66], big_pw[130];
    memset(big_name, 'n', 65); big_name[65] = '\0';
    memset(big_pw, 'p', 129); big_pw[129] = '\0';
    assert(db_create_room(NULL, "x", 0, NULL, &id1) == DB_ERR_ARG);
    assert(db_create_room(db, NULL, 0, NULL, &id1) == DB_ERR_ARG);
    assert(db_create_room(db, "", 0, NULL, &id1) == DB_ERR_ARG);
    assert(db_create_room(db, big_name, 0, NULL, &id1) == DB_ERR_ARG);
    assert(db_create_room(db, "y", 1, big_pw, &id1) == DB_ERR_ARG);
    assert(db_create_room(db, "z", 0, NULL, NULL) == DB_ERR_ARG);
    return 0;
}

static int t_room_password_not_plaintext(Db *db) {
    uint32_t id = 0;
    assert(db_create_room(db, "secret-room", 1, "r00m-s3cret-pw", &id) ==
           DB_OK);
    assert(file_contains(TEST_DB, "r00m-s3cret", 11) != 1);
    assert(file_contains(TEST_DB "-wal", "r00m-s3cret", 11) != 1);
    return 0;
}

static int t_room_get(Db *db) {
    uint32_t pub = 0, priv = 0;
    DbRoom r;
    assert(db_create_room(db, "lobby", 0, NULL, &pub) == DB_OK);
    assert(db_create_room(db, "vip", 1, "pw", &priv) == DB_OK);

    assert(db_get_room(db, pub, &r) == DB_OK);
    assert(r.id == pub && strcmp(r.name, "lobby") == 0 && r.is_private == 0);
    assert(db_get_room(db, priv, &r) == DB_OK);
    assert(r.id == priv && strcmp(r.name, "vip") == 0 && r.is_private == 1);

    assert(db_get_room(db, 999999, &r) == DB_ERR_NOT_FOUND);
    assert(db_get_room(NULL, pub, &r) == DB_ERR_ARG);
    assert(db_get_room(db, pub, NULL) == DB_ERR_ARG);
    return 0;
}

static int t_room_list(Db *db) {
    DbRoom rooms[8];
    size_t n = 99;

    /* empty table */
    assert(db_list_rooms(db, NULL, rooms, 8, &n) == DB_OK);
    assert(n == 0);

    uint32_t id = 0;
    assert(db_create_room(db, "general", 0, NULL, &id) == DB_OK);
    assert(db_create_room(db, "General-VIP", 1, "pw", &id) == DB_OK);
    assert(db_create_room(db, "100%_fun", 0, NULL, &id) == DB_OK);
    assert(db_create_room(db, "music", 0, NULL, &id) == DB_OK);

    /* all, ordered by id, private included */
    assert(db_list_rooms(db, NULL, rooms, 8, &n) == DB_OK);
    assert(n == 4);
    assert(strcmp(rooms[0].name, "general") == 0 && rooms[0].is_private == 0);
    assert(strcmp(rooms[1].name, "General-VIP") == 0 && rooms[1].is_private == 1);
    assert(rooms[0].id < rooms[1].id && rooms[1].id < rooms[2].id);
    assert(db_list_rooms(db, "", rooms, 8, &n) == DB_OK && n == 4);

    /* substring, case-sensitive */
    assert(db_list_rooms(db, "eneral", rooms, 8, &n) == DB_OK);
    assert(n == 2); /* "general" and "General-VIP" */
    assert(db_list_rooms(db, "General", rooms, 8, &n) == DB_OK);
    assert(n == 1 && strcmp(rooms[0].name, "General-VIP") == 0);
    assert(db_list_rooms(db, "nomatch", rooms, 8, &n) == DB_OK && n == 0);

    /* % and _ are literal, not wildcards */
    assert(db_list_rooms(db, "%", rooms, 8, &n) == DB_OK);
    assert(n == 1 && strcmp(rooms[0].name, "100%_fun") == 0);
    assert(db_list_rooms(db, "_", rooms, 8, &n) == DB_OK && n == 1);

    /* cap truncates */
    assert(db_list_rooms(db, NULL, rooms, 2, &n) == DB_OK && n == 2);

    /* bad args */
    char big[66];
    memset(big, 'k', 65); big[65] = '\0';
    assert(db_list_rooms(db, big, rooms, 8, &n) == DB_ERR_ARG);
    assert(db_list_rooms(NULL, NULL, rooms, 8, &n) == DB_ERR_ARG);
    assert(db_list_rooms(db, NULL, NULL, 8, &n) == DB_ERR_ARG);
    assert(db_list_rooms(db, NULL, rooms, 8, NULL) == DB_ERR_ARG);
    return 0;
}

static int t_room_verify_password(Db *db) {
    uint32_t pub = 0, priv = 0;
    assert(db_create_room(db, "lobby", 0, NULL, &pub) == DB_OK);
    assert(db_create_room(db, "vip", 1, "right-pw", &priv) == DB_OK);

    /* public: anything passes */
    assert(db_verify_room_password(db, pub, NULL) == DB_OK);
    assert(db_verify_room_password(db, pub, "whatever") == DB_OK);

    /* private */
    assert(db_verify_room_password(db, priv, "right-pw") == DB_OK);
    assert(db_verify_room_password(db, priv, "wrong") == DB_ERR_BAD_PASSWORD);
    assert(db_verify_room_password(db, priv, "") == DB_ERR_BAD_PASSWORD);
    assert(db_verify_room_password(db, priv, NULL) == DB_ERR_BAD_PASSWORD);

    assert(db_verify_room_password(db, 999999, "x") == DB_ERR_NOT_FOUND);
    assert(db_verify_room_password(NULL, priv, "x") == DB_ERR_ARG);
    char big[130];
    memset(big, 'p', 129); big[129] = '\0';
    assert(db_verify_room_password(db, priv, big) == DB_ERR_ARG);
    return 0;
}

static int t_room_count(Db *db) {
    uint32_t n = 99, id = 0;
    assert(db_count_rooms(db, &n) == DB_OK);
    assert(n == 0);
    assert(db_create_room(db, "a", 0, NULL, &id) == DB_OK);
    assert(db_create_room(db, "b", 1, "pw", &id) == DB_OK);
    assert(db_count_rooms(db, &n) == DB_OK && n == 2);
    /* a failed (duplicate) create does not count */
    assert(db_create_room(db, "a", 0, NULL, &id) == DB_ERR_EXISTS);
    assert(db_count_rooms(db, &n) == DB_OK && n == 2);

    assert(db_count_rooms(NULL, &n) == DB_ERR_ARG);
    assert(db_count_rooms(db, NULL) == DB_ERR_ARG);
    return 0;
}

static void test_rooms(void) {
    with_db(t_room_count);
    with_db(t_room_create);
    with_db(t_room_password_not_plaintext);
    with_db(t_room_get);
    with_db(t_room_list);
    with_db(t_room_verify_password);
}

/* --- messages (docs/db.md 9.4) --- */

static DbMessage mk(uint32_t room, uint32_t sender, uint64_t ts,
                    const char *text) {
    DbMessage m = {room, sender, ts, text, (uint32_t)strlen(text)};
    return m;
}

static int t_msg_roundtrip(Db *db) {
    uint32_t alice = 0, bob = 0;
    assert(db_register_user(db, "alice", "pw", "Alice", &alice) == DB_OK);
    assert(db_register_user(db, "bob", "pw", "Bob", &bob) == DB_OK);

    DbMessage batch[3] = {mk(1, alice, 1000, "hello"),
                          mk(1, bob, 1001, "hi alice"),
                          mk(1, alice, 1002, "how are you")};
    assert(db_insert_messages(db, batch, 3) == DB_OK);
    assert(db_insert_messages(db, NULL, 0) == DB_OK); /* empty batch: no-op */
    assert(db_init_schema(db) == DB_OK);              /* data survives */

    static DbHistoryMsg out[DB_HISTORY_MAX];
    size_t n = 99;
    assert(db_load_history(db, 1, 50, out, &n) == DB_OK);
    assert(n == 3);
    assert(strcmp(out[0].sender_name, "Alice") == 0 && out[0].server_ts_ms == 1000);
    assert(out[0].content_len == 5 && strcmp(out[0].content, "hello") == 0);
    assert(strcmp(out[1].sender_name, "Bob") == 0 && out[1].server_ts_ms == 1001);
    assert(strcmp(out[2].content, "how are you") == 0);
    return 0;
}

static int t_msg_validation_and_atomicity(Db *db) {
    uint32_t u = 0;
    assert(db_register_user(db, "alice", "pw", "Alice", &u) == DB_OK);
    static char big[DB_MSG_CONTENT_MAX + 1];
    memset(big, 'x', sizeof(big));
    static DbHistoryMsg out[DB_HISTORY_MAX];
    size_t n = 0;

    /* a bad message in the middle: nothing from the batch is written */
    DbMessage bad_mid[3] = {mk(1, u, 1, "good-1"),
                            {1, u, 2, "x", 0},      /* empty content */
                            mk(1, u, 3, "good-2")};
    assert(db_insert_messages(db, bad_mid, 3) == DB_ERR_ARG);
    assert(db_load_history(db, 1, 50, out, &n) == DB_OK && n == 0);

    /* individual argument checks */
    DbMessage one = mk(1, u, 1, "ok");
    assert(db_insert_messages(NULL, &one, 1) == DB_ERR_ARG);
    assert(db_insert_messages(db, NULL, 1) == DB_ERR_ARG);
    DbMessage m = one; m.content = NULL;
    assert(db_insert_messages(db, &m, 1) == DB_ERR_ARG);
    m = one; m.room_id = 0;
    assert(db_insert_messages(db, &m, 1) == DB_ERR_ARG);
    m = one; m.sender_id = 0;
    assert(db_insert_messages(db, &m, 1) == DB_ERR_ARG);
    m = one; m.content = big; m.content_len = DB_MSG_CONTENT_MAX + 1;
    assert(db_insert_messages(db, &m, 1) == DB_ERR_ARG);

    /* exactly the maximum round-trips */
    m = one; m.content = big; m.content_len = DB_MSG_CONTENT_MAX;
    assert(db_insert_messages(db, &m, 1) == DB_OK);
    assert(db_load_history(db, 1, 1, out, &n) == DB_OK && n == 1);
    assert(out[0].content_len == DB_MSG_CONTENT_MAX);
    assert(memcmp(out[0].content, big, DB_MSG_CONTENT_MAX) == 0);
    return 0;
}

static int t_msg_history_window(Db *db) {
    uint32_t u = 0;
    assert(db_register_user(db, "alice", "pw", "Alice", &u) == DB_OK);
    static DbHistoryMsg out[DB_HISTORY_MAX];
    size_t n = 99;

    /* empty room, and limit bounds */
    assert(db_load_history(db, 1, 10, out, &n) == DB_OK && n == 0);
    assert(db_load_history(db, 1, 0, out, &n) == DB_ERR_ARG);
    assert(db_load_history(db, 1, DB_HISTORY_MAX + 1, out, &n) == DB_ERR_ARG);
    assert(db_load_history(NULL, 1, 10, out, &n) == DB_ERR_ARG);
    assert(db_load_history(db, 1, 10, NULL, &n) == DB_ERR_ARG);
    assert(db_load_history(db, 1, 10, out, NULL) == DB_ERR_ARG);

    DbMessage batch[6] = {mk(1, u, 10, "m1"), mk(1, u, 20, "m2"),
                          mk(2, u, 15, "other-room"), mk(1, u, 30, "m3"),
                          mk(1, u, 40, "m4"), mk(1, u, 50, "m5")};
    assert(db_insert_messages(db, batch, 6) == DB_OK);

    /* newest 3 of room 1, oldest first; room 2 never leaks in */
    assert(db_load_history(db, 1, 3, out, &n) == DB_OK && n == 3);
    assert(strcmp(out[0].content, "m3") == 0);
    assert(strcmp(out[1].content, "m4") == 0);
    assert(strcmp(out[2].content, "m5") == 0);
    assert(db_load_history(db, 2, 50, out, &n) == DB_OK && n == 1);
    assert(strcmp(out[0].content, "other-room") == 0);

    /* equal timestamps keep insertion order */
    DbMessage ties[3] = {mk(3, u, 100, "t1"), mk(3, u, 100, "t2"),
                         mk(3, u, 100, "t3")};
    assert(db_insert_messages(db, ties, 3) == DB_OK);
    assert(db_load_history(db, 3, 50, out, &n) == DB_OK && n == 3);
    assert(strcmp(out[0].content, "t1") == 0 && strcmp(out[2].content, "t3") == 0);
    return 0;
}

static int t_msg_utf8(Db *db) {
    uint32_t u = 0;
    assert(db_register_user(db, "alice", "pw", "愛麗絲", &u) == DB_OK);
    const char *text = "你好，世界 🌏";
    DbMessage m = mk(1, u, 7, text);
    assert(db_insert_messages(db, &m, 1) == DB_OK);
    static DbHistoryMsg out[DB_HISTORY_MAX];
    size_t n = 0;
    assert(db_load_history(db, 1, 5, out, &n) == DB_OK && n == 1);
    assert(out[0].content_len == strlen(text));
    assert(strcmp(out[0].content, text) == 0);
    assert(strcmp(out[0].sender_name, "愛麗絲") == 0);
    return 0;
}

static void test_messages(void) {
    with_db(t_msg_roundtrip);
    with_db(t_msg_validation_and_atomicity);
    with_db(t_msg_history_window);
    with_db(t_msg_utf8);
}

/* --- main --- */

int main(void) {
    test_open_and_schema();
    test_register();
    test_verify();
    test_password_not_plaintext();
    test_get_username();
    test_lookup_user_id();
    test_rooms();
    test_messages();

    printf("test_db: all tests passed\n");
    return 0;
}
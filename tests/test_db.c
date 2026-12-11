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

/* --- main --- */

int main(void) {
    test_open_and_schema();
    test_register();
    test_verify();
    test_password_not_plaintext();
    test_get_username();
    test_lookup_user_id();

    printf("test_db: all tests passed\n");
    return 0;
}
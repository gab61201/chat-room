#define _GNU_SOURCE /* crypt_r + sqlite3 amalgamation */

#include "db.h"

#include <sqlite3.h>
#include <crypt.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

struct Db {
    sqlite3 *h;
};

/* --- helpers --- */

/* crypt's $6$ salt alphabet (RFC 2307 §3.1). */
static const char SALT_CHARS[] =
    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

/* Fill out with a 16-char random salt + "$6$" prefix (19 chars + NUL).
 * glibc's crypt_r does not auto-generate salts (salt=NULL -> NULL),
 * so draw them from /dev/urandom. Returns 0 on success. */
static int make_crypt_salt(char out[20]) {
    unsigned char raw[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    ssize_t n = read(fd, raw, sizeof(raw));
    close(fd);
    if (n != (ssize_t)sizeof(raw)) {
        return -1;
    }
    memcpy(out, "$6$", 3);
    for (int i = 0; i < 16; i++) {
        out[3 + i] = SALT_CHARS[raw[i] & 0x3F];
    }
    out[19] = '\0';
    return 0;
}

static int valid_str(const char *s, size_t max_len) {
    return s != NULL && s[0] != '\0' && strlen(s) <= max_len;
}

/* Hash password against the stored $6$ string (which embeds the salt),
 * compare in constant time. Returns 1 on match. */
static int password_matches(const char *password, const char *stored) {
    struct crypt_data cd;
    cd.initialized = 0;
    char *calc = crypt_r(password, stored, &cd);
    if (calc == NULL) {
        return 0;
    }
    /* constant-time compare over the full stored length */
    size_t n = strlen(stored);
    unsigned diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (unsigned char)calc[i] ^ (unsigned char)stored[i];
    }
    return diff == 0 && strlen(calc) == n;
}

static int exec_no_rows(sqlite3 *h, const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(h, sql, NULL, NULL, &err) != SQLITE_OK) {
        sqlite3_free(err);
        return DB_ERR_IO;
    }
    return DB_OK;
}

/* --- lifecycle --- */

int db_open(const char *path, Db **out) {
    if (path == NULL || out == NULL) {
        return DB_ERR_ARG;
    }

    sqlite3 *h = NULL;
    if (sqlite3_open(path, &h) != SQLITE_OK) {
        sqlite3_close(h);
        return DB_ERR_IO;
    }

    /* Pragmas from docs/db.md §3. synchronous stays NORMAL pending the
     * chat-bench decision (server.md §7 item 8).
     *
     * Order matters: busy_timeout BEFORE journal_mode=WAL. Switching to
     * WAL needs an exclusive lock; with several Workers opening the same
     * file concurrently, an unset timeout makes the loser fail immediately
     * with SQLITE_BUSY instead of waiting. */
    int rc = exec_no_rows(h, "PRAGMA busy_timeout=5000;");
    if (rc == DB_OK) {
        rc = exec_no_rows(h, "PRAGMA journal_mode=WAL;");
    }
    if (rc == DB_OK) {
        rc = exec_no_rows(h, "PRAGMA synchronous=NORMAL;");
    }
    if (rc != DB_OK) {
        sqlite3_close(h);
        return rc;
    }

    *out = (Db *)malloc(sizeof(Db));
    if (*out == NULL) {
        sqlite3_close(h);
        return DB_ERR_IO;
    }
    (*out)->h = h;
    return DB_OK;
}

void db_close(Db *db) {
    if (db == NULL) {
        return;
    }
    if (db->h != NULL) {
        sqlite3_close(db->h);
    }
    free(db);
}

int db_init_schema(Db *db) {
    if (db == NULL || db->h == NULL) {
        return DB_ERR_ARG;
    }
    return exec_no_rows(db->h,
        "CREATE TABLE IF NOT EXISTS accounts ("
        "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  account       TEXT    NOT NULL UNIQUE,"
        "  password_hash TEXT    NOT NULL,"
        "  username      TEXT    NOT NULL,"
        "  created_ms    INTEGER NOT NULL"
        ");");
}

/* --- register --- */

int db_register_user(Db *db, const char *account, const char *password,
                     const char *username, uint32_t *out_id) {
    if (db == NULL || db->h == NULL || out_id == NULL) {
        return DB_ERR_ARG;
    }
    if (!valid_str(account, DB_ACCOUNT_MAX) ||
        !valid_str(password, DB_PASSWORD_MAX) ||
        !valid_str(username, DB_USERNAME_MAX)) {
        return DB_ERR_ARG;
    }

    /* Salt via /dev/urandom; crypt_r hashes against "$6$<salt>". */
    char salted[20];
    if (make_crypt_salt(salted) != 0) {
        return DB_ERR_IO;
    }
    struct crypt_data cd;
    cd.initialized = 0;
    char *hash = crypt_r(password, salted, &cd);
    if (hash == NULL) {
        return DB_ERR_IO;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "INSERT INTO accounts(account, password_hash, username, created_ms)"
        " VALUES(?1, ?2, ?3, CAST(strftime('%s','now') AS INTEGER) * 1000);",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }

    sqlite3_bind_text(stmt, 1, account, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, hash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, username, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_CONSTRAINT || rc == SQLITE_CONSTRAINT_UNIQUE) {
        sqlite3_finalize(stmt);
        return DB_ERR_EXISTS;
    }
    if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    *out_id = (uint32_t)sqlite3_last_insert_rowid(db->h);
    sqlite3_finalize(stmt);
    return DB_OK;
}

/* --- verify --- */

int db_lookup_user_id(Db *db, const char *account, uint32_t *out_user_id) {
    if (db == NULL || db->h == NULL || out_user_id == NULL) {
        return DB_ERR_ARG;
    }
    if (!valid_str(account, DB_ACCOUNT_MAX)) {
        return DB_ERR_ARG;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT id FROM accounts WHERE account = ?1;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_text(stmt, 1, account, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return DB_ERR_NOT_FOUND;
    }
    *out_user_id = (uint32_t)sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return DB_OK;
}

int db_verify_user(Db *db, const char *account, const char *password,
                   uint32_t *out_user_id) {
    if (db == NULL || db->h == NULL || out_user_id == NULL) {
        return DB_ERR_ARG;
    }
    if (!valid_str(account, DB_ACCOUNT_MAX) ||
        !valid_str(password, DB_PASSWORD_MAX)) {
        return DB_ERR_ARG;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT id, password_hash FROM accounts WHERE account = ?1;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_text(stmt, 1, account, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return DB_ERR_NOT_FOUND; /* unknown account == wrong password */
    }
    const char *stored = (const char *)sqlite3_column_text(stmt, 1);
    if (stored == NULL || !password_matches(password, stored)) {
        sqlite3_finalize(stmt);
        return DB_ERR_NOT_FOUND;
    }
    *out_user_id = (uint32_t)sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return DB_OK;
}

/* --- username lookup --- */

int db_get_username(Db *db, uint32_t user_id, char *out, size_t out_cap) {
    if (db == NULL || db->h == NULL || out == NULL || out_cap == 0) {
        return DB_ERR_ARG;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT username FROM accounts WHERE id = ?1;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)user_id);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return DB_ERR_NOT_FOUND;
    }
    const char *name = (const char *)sqlite3_column_text(stmt, 0);
    size_t len = name != NULL ? strlen(name) : 0;
    if (name != NULL && len + 1 > out_cap) {
        sqlite3_finalize(stmt);
        return DB_ERR_ARG; /* buffer too small */
    }
    if (name != NULL) {
        memcpy(out, name, len + 1);
    } else {
        out[0] = '\0';
    }
    sqlite3_finalize(stmt);
    return DB_OK;
}
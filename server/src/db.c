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

/* Hash a new password with a fresh random salt into out ($6$<salt>$<hash>,
 * at most 128 chars + NUL for SHA-512 crypt). Returns 0 on success. */
static int hash_new_password(const char *password, char out[128]) {
    char salted[20];
    if (make_crypt_salt(salted) != 0) {
        return -1;
    }
    struct crypt_data cd;
    cd.initialized = 0;
    char *hash = crypt_r(password, salted, &cd);
    if (hash == NULL || strlen(hash) >= 128) {
        return -1;
    }
    strcpy(out, hash);
    return 0;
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
        ");"
        "CREATE TABLE IF NOT EXISTS rooms ("
        "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name          TEXT    NOT NULL UNIQUE,"
        "  is_private    INTEGER NOT NULL,"
        "  password_hash TEXT,"
        "  created_ms    INTEGER NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS messages ("
        "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  room_id      INTEGER NOT NULL,"
        "  sender_id    INTEGER NOT NULL,"
        "  server_ts_ms INTEGER NOT NULL,"
        "  content      TEXT    NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_messages_room_ts"
        "  ON messages(room_id, server_ts_ms, id);");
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

    char hash[128];
    if (hash_new_password(password, hash) != 0) {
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
/* --- rooms (docs/db.md §8) --- */

int db_create_room(Db *db, const char *name, int is_private,
                   const char *password, uint32_t *out_id) {
    if (db == NULL || db->h == NULL || out_id == NULL) {
        return DB_ERR_ARG;
    }
    if (!valid_str(name, DB_ROOM_NAME_MAX)) {
        return DB_ERR_ARG;
    }

    char hash[128];
    int priv = is_private ? 1 : 0;
    if (priv) {
        if (!valid_str(password, DB_ROOM_PASSWORD_MAX)) {
            return DB_ERR_ARG;
        }
        if (hash_new_password(password, hash) != 0) {
            return DB_ERR_IO;
        }
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "INSERT INTO rooms(name, is_private, password_hash, created_ms)"
        " VALUES(?1, ?2, ?3, CAST(strftime('%s','now') AS INTEGER) * 1000);",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, priv);
    if (priv) {
        sqlite3_bind_text(stmt, 3, hash, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, 3);
    }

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

/* Copy columns (id, name, is_private) of the current row into out. */
static void fill_room(sqlite3_stmt *stmt, DbRoom *out) {
    out->id = (uint32_t)sqlite3_column_int64(stmt, 0);
    const char *name = (const char *)sqlite3_column_text(stmt, 1);
    if (name == NULL) {
        name = "";
    }
    strncpy(out->name, name, DB_ROOM_NAME_MAX);
    out->name[DB_ROOM_NAME_MAX] = '\0';
    out->is_private = sqlite3_column_int(stmt, 2) != 0 ? 1 : 0;
}

int db_get_room(Db *db, uint32_t room_id, DbRoom *out) {
    if (db == NULL || db->h == NULL || out == NULL) {
        return DB_ERR_ARG;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT id, name, is_private FROM rooms WHERE id = ?1;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)room_id);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return DB_ERR_NOT_FOUND;
    }
    fill_room(stmt, out);
    sqlite3_finalize(stmt);
    return DB_OK;
}

int db_list_rooms(Db *db, const char *keyword, DbRoom *out, size_t cap,
                  size_t *out_count) {
    if (db == NULL || db->h == NULL || out == NULL || out_count == NULL) {
        return DB_ERR_ARG;
    }
    if (keyword == NULL) {
        keyword = "";
    }
    if (strlen(keyword) > DB_ROOM_NAME_MAX) {
        return DB_ERR_ARG;
    }

    /* instr() = literal substring: '%' and '_' are not wildcards. An empty
     * keyword matches everything. */
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT id, name, is_private FROM rooms"
        " WHERE ?1 = '' OR instr(name, ?1) > 0 ORDER BY id;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_text(stmt, 1, keyword, -1, SQLITE_TRANSIENT);

    size_t n = 0;
    while (n < cap && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        fill_room(stmt, &out[n]);
        n++;
    }
    sqlite3_finalize(stmt);
    if (n < cap && rc != SQLITE_DONE) {
        return DB_ERR_IO;
    }
    *out_count = n;
    return DB_OK;
}

int db_verify_room_password(Db *db, uint32_t room_id, const char *password) {
    if (db == NULL || db->h == NULL) {
        return DB_ERR_ARG;
    }
    if (password != NULL && strlen(password) > DB_ROOM_PASSWORD_MAX) {
        return DB_ERR_ARG;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT is_private, password_hash FROM rooms WHERE id = ?1;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)room_id);

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return DB_ERR_NOT_FOUND;
    }
    int result = DB_OK;
    if (sqlite3_column_int(stmt, 0) != 0) {
        const char *stored = (const char *)sqlite3_column_text(stmt, 1);
        if (password == NULL || password[0] == '\0' || stored == NULL ||
            !password_matches(password, stored)) {
            result = DB_ERR_BAD_PASSWORD;
        }
    }
    sqlite3_finalize(stmt);
    return result;
}

int db_count_rooms(Db *db, uint32_t *out_count) {
    if (db == NULL || db->h == NULL || out_count == NULL) {
        return DB_ERR_ARG;
    }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db->h, "SELECT COUNT(*) FROM rooms;", -1, &stmt,
                           NULL) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    *out_count = (uint32_t)sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return DB_OK;
}

/* --- messages (docs/db.md §9) --- */

int db_insert_messages(Db *db, const DbMessage *msgs, size_t n) {
    if (db == NULL || db->h == NULL || (msgs == NULL && n > 0)) {
        return DB_ERR_ARG;
    }
    /* Validate the whole batch before touching the DB: a bad message must
     * not leave a partial batch behind. */
    for (size_t i = 0; i < n; i++) {
        if (msgs[i].content == NULL || msgs[i].content_len == 0 ||
            msgs[i].content_len > DB_MSG_CONTENT_MAX ||
            msgs[i].room_id == 0 || msgs[i].sender_id == 0) {
            return DB_ERR_ARG;
        }
    }
    if (n == 0) {
        return DB_OK;
    }

    sqlite3_stmt *stmt = NULL;
    if (exec_no_rows(db->h, "BEGIN;") != DB_OK) {
        return DB_ERR_IO;
    }
    int rc = sqlite3_prepare_v2(db->h,
        "INSERT INTO messages(room_id, sender_id, server_ts_ms, content)"
        " VALUES(?1, ?2, ?3, ?4);", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        exec_no_rows(db->h, "ROLLBACK;");
        return DB_ERR_IO;
    }
    for (size_t i = 0; i < n; i++) {
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)msgs[i].room_id);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)msgs[i].sender_id);
        sqlite3_bind_int64(stmt, 3, (sqlite3_int64)msgs[i].server_ts_ms);
        sqlite3_bind_text(stmt, 4, msgs[i].content,
                          (int)msgs[i].content_len, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            exec_no_rows(db->h, "ROLLBACK;");
            return DB_ERR_IO;
        }
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    if (exec_no_rows(db->h, "COMMIT;") != DB_OK) {
        exec_no_rows(db->h, "ROLLBACK;");
        return DB_ERR_IO;
    }
    return DB_OK;
}

int db_load_history(Db *db, uint32_t room_id, uint32_t limit,
                    DbHistoryMsg *out, size_t *out_count) {
    if (db == NULL || db->h == NULL || out == NULL || out_count == NULL ||
        limit == 0 || limit > DB_HISTORY_MAX) {
        return DB_ERR_ARG;
    }

    /* Inner query picks the newest `limit`; the outer one flips them into
     * chronological order. */
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->h,
        "SELECT name, ts, content FROM ("
        "  SELECT m.id AS id, COALESCE(a.username, '') AS name,"
        "         m.server_ts_ms AS ts, m.content AS content"
        "  FROM messages m LEFT JOIN accounts a ON a.id = m.sender_id"
        "  WHERE m.room_id = ?1"
        "  ORDER BY m.server_ts_ms DESC, m.id DESC LIMIT ?2)"
        " ORDER BY ts ASC, id ASC;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return DB_ERR_IO;
    }
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)room_id);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)limit);

    size_t n = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && n < limit) {
        DbHistoryMsg *m = &out[n];
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        strncpy(m->sender_name, name != NULL ? name : "", DB_USERNAME_MAX);
        m->sender_name[DB_USERNAME_MAX] = '\0';
        m->server_ts_ms = (uint64_t)sqlite3_column_int64(stmt, 1);
        const void *text = sqlite3_column_blob(stmt, 2);
        int len = sqlite3_column_bytes(stmt, 2);
        if (len < 0 || (size_t)len > DB_MSG_CONTENT_MAX) {
            len = 0;
        }
        if (len > 0) {
            memcpy(m->content, text, (size_t)len);
        }
        m->content[len] = '\0';
        m->content_len = (uint32_t)len;
        n++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        return DB_ERR_IO;
    }
    *out_count = n;
    return DB_OK;
}

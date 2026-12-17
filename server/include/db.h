#ifndef CHAT_DB_H
#define CHAT_DB_H

/* SQLite persistence module — accounts table only (docs/db.md).
 *
 * One Db = one sqlite3 connection. Workers each open the same DB file
 * (WAL mode) for low-frequency account reads/writes; the Writer process
 * owns the message write path (a later unit). Master never touches DB.
 *
 * Passwords are stored as libc crypt() $6$ (SHA-512) strings: the salt
 * is embedded in the hash, plaintext never reaches the database.
 * Brute-force protection is the shm block table (5 fails / 60 s), not
 * hash cost.
 *
 * Vendored SQLite amalgamation lives in third_party/sqlite (docs/db.md
 * §2.1 option B); no system sqlite-devel required.
 */

#include <stddef.h>
#include <stdint.h>

typedef enum {
    DB_OK            = 0,
    DB_ERR_ARG       = -400, /* NULL pointer, empty string, over-limit length */
    DB_ERR_IO        = -401, /* open/schema/sqlite operation failed */
    DB_ERR_EXISTS    = -402, /* register: account already taken */
    DB_ERR_NOT_FOUND = -403, /* verify: no such account (== wrong password);
                              * rooms: no such room */
    DB_ERR_BAD_PASSWORD = -404 /* room password mismatch (private room) */
} DbError;

/* Field length limits, per packet.md §4.3 (bytes, excluding NUL). */
#define DB_ACCOUNT_MAX   64U
#define DB_PASSWORD_MAX  128U
#define DB_USERNAME_MAX  64U

typedef struct Db Db; /* opaque: wraps a sqlite3* */

/* Open (creating if needed) the DB file and apply the §3 pragmas
 * (WAL, busy_timeout=5000, synchronous=NORMAL). On success returns
 * DB_OK and stores the handle via *out; on failure returns
 * DB_ERR_IO / DB_ERR_ARG and leaves *out untouched. */
int db_open(const char *path, Db **out);

/* Close and free. NULL-safe. */
void db_close(Db *db);

/* Create the schema (IF NOT EXISTS, idempotent). */
int db_init_schema(Db *db);

/* Register a new account. account/password/username must be non-empty,
 * within DB_ACCOUNT_MAX / DB_PASSWORD_MAX / DB_USERNAME_MAX bytes, and
 * DB_OK on success with the new id (user_id) via *out_id. Duplicate
 * account returns DB_ERR_EXISTS; bad arguments DB_ERR_ARG; sqlite
 * errors DB_ERR_IO. */
int db_register_user(Db *db, const char *account, const char *password,
                     const char *username, uint32_t *out_id);

/* Verify credentials. Wrong password and unknown account both return
 * DB_ERR_NOT_FOUND — callers map either to INVALID_CREDENTIALS so the
 * protocol never reveals whether an account exists. On success returns
 * DB_OK with the user id via *out_user_id. */
int db_verify_user(Db *db, const char *account, const char *password,
                   uint32_t *out_user_id);

/* Fetch a display name. Writes a NUL-terminated string into out (needs
 * out_cap >= strlen(username) + 1) or returns DB_ERR_ARG when out_cap
 * is too small. Unknown user_id returns DB_ERR_NOT_FOUND. Used by
 * OP_LOGIN_RESP (packet.md §4.3). */
int db_get_username(Db *db, uint32_t user_id, char *out, size_t out_cap);

/* Look up a user id by account WITHOUT touching the password. Needed
 * by the login dispatch (docs/dispatch.md §3.4 option A): the shm
 * block table is keyed by user_id, but at login time only the account
 * is known, and failures must only be recorded for accounts that
 * exist. Unknown account returns DB_ERR_NOT_FOUND. */
int db_lookup_user_id(Db *db, const char *account, uint32_t *out_user_id);

/* --- rooms (docs/db.md §8) --- */

#define DB_ROOM_NAME_MAX      64U
#define DB_ROOM_PASSWORD_MAX  128U

typedef struct {
    uint32_t id;
    char     name[DB_ROOM_NAME_MAX + 1]; /* NUL-terminated */
    uint8_t  is_private;
} DbRoom;

/* Create a room. name: non-empty, <= DB_ROOM_NAME_MAX. is_private = 1
 * requires a non-empty password <= DB_ROOM_PASSWORD_MAX, stored as a
 * crypt $6$ hash; is_private = 0 ignores password (NULL or ""). Returns
 * DB_OK with the new id via *out_id; duplicate name DB_ERR_EXISTS; bad
 * arguments DB_ERR_ARG; sqlite errors DB_ERR_IO. */
int db_create_room(Db *db, const char *name, int is_private,
                   const char *password, uint32_t *out_id);

/* Fetch one room by id. Unknown id returns DB_ERR_NOT_FOUND. */
int db_get_room(Db *db, uint32_t room_id, DbRoom *out);

/* List rooms ordered by id, including private ones. keyword is a
 * case-sensitive substring match on the name (no wildcards; NULL or ""
 * = all; > DB_ROOM_NAME_MAX returns DB_ERR_ARG). At most cap rooms are
 * written to out; the count is returned via *out_count. */
int db_list_rooms(Db *db, const char *keyword, DbRoom *out, size_t cap,
                  size_t *out_count);

/* Number of rooms (used to seed shm total_rooms at startup). Returns
 * DB_OK with *out_count; NULL arguments DB_ERR_ARG; sqlite errors
 * DB_ERR_IO. */
int db_count_rooms(Db *db, uint32_t *out_count);

/* Check a join password. Public room: always DB_OK. Private room: NULL,
 * "" or a wrong password returns DB_ERR_BAD_PASSWORD. Unknown room
 * returns DB_ERR_NOT_FOUND; password longer than DB_ROOM_PASSWORD_MAX
 * returns DB_ERR_ARG. */
int db_verify_room_password(Db *db, uint32_t room_id, const char *password);

/* --- messages (docs/db.md §9) --- */

#define DB_MSG_CONTENT_MAX  4096U
#define DB_HISTORY_MAX      200U

typedef struct {
    uint32_t    room_id;       /* non-zero */
    uint32_t    sender_id;     /* non-zero */
    uint64_t    server_ts_ms;
    const char *content;       /* need not be NUL-terminated */
    uint32_t    content_len;   /* 1..DB_MSG_CONTENT_MAX */
} DbMessage;

typedef struct {
    char     sender_name[DB_USERNAME_MAX + 1];
    uint64_t server_ts_ms;
    uint32_t content_len;
    char     content[DB_MSG_CONTENT_MAX + 1]; /* NUL-terminated for convenience */
} DbHistoryMsg;

/* Insert n messages in ONE transaction. n == 0 is a no-op. Every message
 * is validated first: any bad one returns DB_ERR_ARG and nothing is
 * written. A sqlite failure mid-batch rolls the whole batch back and
 * returns DB_ERR_IO. */
int db_insert_messages(Db *db, const DbMessage *msgs, size_t n);

/* Newest `limit` (1..DB_HISTORY_MAX, else DB_ERR_ARG) messages of a room,
 * oldest first, into out (capacity >= limit). The count is returned via
 * *out_count. Ties on the timestamp are ordered by insertion. */
int db_load_history(Db *db, uint32_t room_id, uint32_t limit,
                    DbHistoryMsg *out, size_t *out_count);

#endif /* CHAT_DB_H */
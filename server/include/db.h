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
    DB_ERR_NOT_FOUND = -403  /* verify: no such account (== wrong password) */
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

#endif /* CHAT_DB_H */
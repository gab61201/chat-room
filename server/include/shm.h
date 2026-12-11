#ifndef CHAT_SHM_H
#define CHAT_SHM_H

/* POSIX Shared Memory module (docs/server.md §4.1).
 *
 * Holds only global state that every process must read: online counters,
 * request counter, and the cross-Worker login block table. Per-connection
 * session state stays inside each Worker and never enters shm.
 *
 * Layout is fixed and mmap-able; the mutex is PTHREAD_PROCESS_SHARED so
 * Master / Workers / Writer can all lock it.
 *
 * Time base: CLOCK_MONOTONIC milliseconds (same machine => same base).
 */

#include <pthread.h>
#include <stdint.h>

/* Consecutive login failures before an account is blocked. */
#define SHM_BLOCK_THRESHOLD 5U
/* A blocked account auto-unblocks after this many seconds. */
#define SHM_BLOCK_SECONDS   60U

typedef enum {
    SHM_OK            = 0,
    SHM_ERR_IO        = -200, /* shm_open/ftruncate/mmap failed */
    SHM_ERR_ARG       = -201, /* NULL pointer or bad name */
    SHM_ERR_RANGE     = -202, /* user_id >= account capacity */
    SHM_ERR_UNDERFLOW = -203  /* online_users would go negative */
} ShmError;

/* Per-account block-table entry. block_until_ms == 0 means not blocked. */
typedef struct {
    uint32_t fail_count;
    uint64_t block_until_ms;
} shm_account_t;

/* Shared-memory layout. accounts[] is indexed by user_id and must be
 * allocated with room for account_cap entries (see shm_create). */
typedef struct {
    pthread_mutex_t lock;   /* PTHREAD_PROCESS_SHARED */
    uint32_t online_users;
    uint32_t total_rooms;
    uint64_t total_requests;
    uint32_t account_cap;   /* capacity of accounts[] */
    shm_account_t accounts[];
} shm_global_t;

/* Master side: create (O_CREAT|O_EXCL) and zero-initialize the region,
 * size = struct + account_cap * sizeof(shm_account_t). On success *out
 * points at the mapped region. Returns SHM_OK or negative ShmError. */
int shm_create(const char *name, uint32_t account_cap, shm_global_t **out);

/* Worker/Writer side: attach an existing region created by shm_create.
 * Returns SHM_OK or negative ShmError. */
int shm_attach(const char *name, shm_global_t **out);

/* munmap the region (does not unlink the name). */
void shm_detach(shm_global_t *shm);

/* shm_unlink the named object (call once at shutdown, after all detach). */
int shm_destroy(const char *name);

/* --- Mutating / querying operations (all hold the mutex internally) --- */

/* Increment total_requests by 1. */
void shm_inc_requests(shm_global_t *shm);

/* online_users += 1 / -= 1. shm_online_sub returns SHM_ERR_UNDERFLOW if
 * the counter is already 0 and leaves it unchanged. */
int shm_online_add(shm_global_t *shm);
int shm_online_sub(shm_global_t *shm);

/* Record one failed login for user_id: fail_count += 1; when fail_count
 * reaches SHM_BLOCK_THRESHOLD the account is blocked until now +
 * SHM_BLOCK_SECONDS. Returns the new fail_count, SHM_ERR_RANGE if
 * user_id >= account_cap, or SHM_ERR_IO if the clock fails. */
int shm_record_login_fail(shm_global_t *shm, uint32_t user_id);

/* 1 if the account is currently blocked, 0 otherwise. An expired block is
 * cleared in place (fail_count reset, unblocked). SHM_ERR_RANGE if
 * user_id >= account_cap. */
int shm_is_blocked(shm_global_t *shm, uint32_t user_id);

/* Reset a successful account's failure state (fail_count = 0, unblocked). */
void shm_clear_login_fail(shm_global_t *shm, uint32_t user_id);

#endif /* CHAT_SHM_H */
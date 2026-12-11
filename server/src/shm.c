#define _POSIX_C_SOURCE 200809L

#include "shm.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t shm_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

static size_t region_size(uint32_t account_cap) {
    return sizeof(shm_global_t) + (size_t)account_cap * sizeof(shm_account_t);
}

static int init_lock(pthread_mutex_t *lock) {
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc != 0)
        return SHM_ERR_IO;
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    rc = pthread_mutex_init(lock, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc == 0 ? SHM_OK : SHM_ERR_IO;
}

int shm_create(const char *name, uint32_t account_cap, shm_global_t **out) {
    if (name == NULL || name[0] != '/' || out == NULL)
        return SHM_ERR_ARG;

    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        return SHM_ERR_IO;

    size_t size = region_size(account_cap);
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        shm_unlink(name);
        return SHM_ERR_IO;
    }

    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) {
        shm_unlink(name);
        return SHM_ERR_IO;
    }

    shm_global_t *shm = ptr;
    memset(shm, 0, size);
    shm->account_cap = account_cap;

    int rc = init_lock(&shm->lock);
    if (rc != SHM_OK) {
        munmap(ptr, size);
        return rc;
    }

    *out = shm;
    return SHM_OK;
}

int shm_attach(const char *name, shm_global_t **out) {
    if (name == NULL || name[0] != '/' || out == NULL)
        return SHM_ERR_ARG;

    int fd = shm_open(name, O_RDWR, 0600);
    if (fd < 0)
        return SHM_ERR_IO;

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(shm_global_t)) {
        close(fd);
        return SHM_ERR_IO;
    }

    void *ptr = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED)
        return SHM_ERR_IO;

    *out = ptr;
    return SHM_OK;
}

void shm_detach(shm_global_t *shm) {
    if (shm == NULL)
        return;
    size_t size = region_size(shm->account_cap);
    pthread_mutex_destroy(&shm->lock);
    munmap(shm, size);
}

int shm_destroy(const char *name) {
    if (name == NULL || name[0] != '/')
        return SHM_ERR_ARG;
    return shm_unlink(name) == 0 ? SHM_OK : SHM_ERR_IO;
}

void shm_inc_requests(shm_global_t *shm) {
    pthread_mutex_lock(&shm->lock);
    shm->total_requests++;
    pthread_mutex_unlock(&shm->lock);
}

int shm_online_add(shm_global_t *shm) {
    pthread_mutex_lock(&shm->lock);
    shm->online_users++;
    pthread_mutex_unlock(&shm->lock);
    return SHM_OK;
}

int shm_online_sub(shm_global_t *shm) {
    pthread_mutex_lock(&shm->lock);
    if (shm->online_users == 0) {
        pthread_mutex_unlock(&shm->lock);
        return SHM_ERR_UNDERFLOW;
    }
    shm->online_users--;
    pthread_mutex_unlock(&shm->lock);
    return SHM_OK;
}

int shm_record_login_fail(shm_global_t *shm, uint32_t user_id) {
    if (user_id >= shm->account_cap)
        return SHM_ERR_RANGE;

    pthread_mutex_lock(&shm->lock);
    shm_account_t *acct = &shm->accounts[user_id];
    acct->fail_count++;
    if (acct->fail_count >= SHM_BLOCK_THRESHOLD) {
        uint64_t now = shm_now_ms();
        acct->block_until_ms = now + (uint64_t)SHM_BLOCK_SECONDS * 1000ULL;
    }
    uint32_t count = acct->fail_count;
    pthread_mutex_unlock(&shm->lock);
    return (int)count;
}

int shm_is_blocked(shm_global_t *shm, uint32_t user_id) {
    if (user_id >= shm->account_cap)
        return SHM_ERR_RANGE;

    pthread_mutex_lock(&shm->lock);
    shm_account_t *acct = &shm->accounts[user_id];
    int blocked = 0;
    if (acct->block_until_ms != 0) {
        if (shm_now_ms() >= acct->block_until_ms) {
            /* 到期：就地清除封鎖狀態 */
            acct->fail_count = 0;
            acct->block_until_ms = 0;
        } else {
            blocked = 1;
        }
    }
    pthread_mutex_unlock(&shm->lock);
    return blocked;
}

void shm_clear_login_fail(shm_global_t *shm, uint32_t user_id) {
    if (user_id >= shm->account_cap)
        return;

    pthread_mutex_lock(&shm->lock);
    shm_account_t *acct = &shm->accounts[user_id];
    acct->fail_count = 0;
    acct->block_until_ms = 0;
    pthread_mutex_unlock(&shm->lock);
}
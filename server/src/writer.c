#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "writer.h"

#include "log.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

/* Field rules shared by the sender and the receiver (docs/writer.md §3). */
static int fields_valid(uint32_t room_id, uint32_t sender_id,
                        uint32_t content_len) {
    return room_id != 0 && sender_id != 0 && content_len != 0 &&
           content_len <= DB_MSG_CONTENT_MAX;
}

int writer_init(Writer *w, int in_fd, Db *db, uint32_t batch_max,
                uint32_t flush_ms) {
    if (w == NULL || in_fd < 0 || db == NULL) {
        return WRITER_ERR_ARG;
    }
    memset(w, 0, sizeof(*w));
    w->in_fd = in_fd;
    w->db = db;
    w->batch_max = batch_max != 0 ? batch_max : WRITER_BATCH_MAX_DEFAULT;
    w->flush_ms = flush_ms != 0 ? flush_ms : WRITER_FLUSH_MS_DEFAULT;
    return WRITER_OK;
}

int writer_send(int out_fd, const DbMessage *msg) {
    if (out_fd < 0 || msg == NULL || msg->content == NULL ||
        !fields_valid(msg->room_id, msg->sender_id, msg->content_len)) {
        return WRITER_ERR_ARG;
    }

    uint8_t buf[sizeof(WriterMsgHeader) + DB_MSG_CONTENT_MAX];
    WriterMsgHeader h;
    memset(&h, 0, sizeof(h));
    h.room_id = msg->room_id;
    h.sender_id = msg->sender_id;
    h.server_ts_ms = msg->server_ts_ms;
    h.content_len = msg->content_len;
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), msg->content, msg->content_len);
    size_t len = sizeof(h) + msg->content_len;

    for (;;) {
        ssize_t n = send(out_fd, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n == (ssize_t)len) {
            return WRITER_OK;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                      errno == ENOBUFS)) {
            return WRITER_ERR_FULL;
        }
        return WRITER_ERR_IO;
    }
}

/* Current batch: messages point into a content pool of batch_max slots. */
typedef struct {
    DbMessage *msgs;
    char      *pool;     /* batch_max * DB_MSG_CONTENT_MAX bytes */
    uint32_t   count;
    uint64_t   first_ms; /* arrival time of the first message in the batch */
} Batch;

/* Commit the batch in one transaction. A failed batch is dropped and
 * counted: the Writer keeps running (docs/writer.md §5). */
static void flush(Writer *w, Batch *b) {
    if (b->count == 0) {
        return;
    }
    int rc = db_insert_messages(w->db, b->msgs, b->count);
    if (rc == DB_OK) {
        w->flushed_msgs += b->count;
        w->flushed_batches += 1;
    } else {
        w->dropped_msgs += b->count;
        log_msg(LOG_ERROR, "writer: dropped a batch of %u message(s) (db rc=%d)",
                (unsigned)b->count, rc);
    }
    b->count = 0;
}

/* Parse one datagram and append it to the batch. Malformed datagrams are
 * dropped one by one so they never poison a good batch. */
static void accept_datagram(Writer *w, Batch *b, const uint8_t *buf,
                            size_t len) {
    WriterMsgHeader h;
    if (len < sizeof(h)) {
        w->dropped_msgs++;
        return;
    }
    memcpy(&h, buf, sizeof(h));
    if (!fields_valid(h.room_id, h.sender_id, h.content_len) ||
        len != sizeof(h) + h.content_len) {
        w->dropped_msgs++;
        return;
    }

    if (b->count == 0) {
        b->first_ms = now_ms();
    }
    char *slot = b->pool + (size_t)b->count * DB_MSG_CONTENT_MAX;
    memcpy(slot, buf + sizeof(h), h.content_len);
    DbMessage *m = &b->msgs[b->count];
    m->room_id = h.room_id;
    m->sender_id = h.sender_id;
    m->server_ts_ms = h.server_ts_ms;
    m->content = slot;
    m->content_len = h.content_len;
    b->count++;

    if (b->count >= w->batch_max) {
        flush(w, b);
    }
}

int writer_run(Writer *w) {
    if (w == NULL) {
        return WRITER_ERR_ARG;
    }

    Batch b;
    b.count = 0;
    b.first_ms = 0;
    b.msgs = calloc(w->batch_max, sizeof(DbMessage));
    b.pool = malloc((size_t)w->batch_max * DB_MSG_CONTENT_MAX);
    if (b.msgs == NULL || b.pool == NULL) {
        free(b.msgs);
        free(b.pool);
        return WRITER_ERR_IO;
    }

    /* MSG_TRUNC makes recv report the real datagram length even when it is
     * longer than the buffer, so oversize datagrams fail the length check. */
    uint8_t rbuf[sizeof(WriterMsgHeader) + DB_MSG_CONTENT_MAX];
    int rc = WRITER_OK;
    int eof = 0;

    while (!eof) {
        int timeout = -1;
        if (b.count > 0) {
            uint64_t due = b.first_ms + w->flush_ms;
            uint64_t now = now_ms();
            timeout = due > now ? (int)(due - now) : 0;
        }

        struct pollfd pfd = {w->in_fd, POLLIN, 0};
        int pr = poll(&pfd, 1, timeout);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = WRITER_ERR_IO;
            break;
        }

        if (pr > 0) {
            for (;;) {
                ssize_t r = recv(w->in_fd, rbuf, sizeof(rbuf),
                                 MSG_DONTWAIT | MSG_TRUNC);
                if (r < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    rc = WRITER_ERR_IO;
                    eof = 1;
                    break;
                }
                if (r == 0) { /* every sender closed: time to retire */
                    eof = 1;
                    break;
                }
                accept_datagram(w, &b, rbuf, (size_t)r);
            }
        }

        if (!eof && b.count > 0 && now_ms() >= b.first_ms + w->flush_ms) {
            flush(w, &b);
        }
    }

    flush(w, &b); /* drain the remainder before exiting (server.md §7 #6) */
    free(b.msgs);
    free(b.pool);
    return rc;
}

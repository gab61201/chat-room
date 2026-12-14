#ifndef CHAT_WRITER_H
#define CHAT_WRITER_H

/* Writer loop (docs/writer.md): the single process that persists chat
 * messages. Receives messages over a SOCK_SEQPACKET channel shared by all
 * Workers, batches them, and commits each batch in one transaction via
 * db_insert_messages (docs/server.md §5).
 *
 * This unit is the loop plus the sender-side helper only; forking the
 * process and the Worker hand-off are a later unit.
 */

#include "db.h"

#include <stdint.h>

#define WRITER_BATCH_MAX_DEFAULT 100U /* server.md §5.3 */
#define WRITER_FLUSH_MS_DEFAULT   50U

typedef enum {
    WRITER_OK       = 0,
    WRITER_ERR_ARG  = -600, /* NULL, bad length, illegal field */
    WRITER_ERR_FULL = -601, /* sender: channel buffer full (back-pressure) */
    WRITER_ERR_IO   = -602  /* IPC or fatal loop error */
} WriterError;

/* Wire header of one datagram (host byte order, same machine). The
 * datagram length must be exactly sizeof(WriterMsgHeader) + content_len. */
typedef struct {
    uint32_t room_id;     /* non-zero */
    uint32_t sender_id;   /* non-zero */
    uint64_t server_ts_ms;
    uint32_t content_len; /* 1..DB_MSG_CONTENT_MAX */
    uint32_t reserved;    /* 0 */
} WriterMsgHeader;

typedef struct {
    int      in_fd;      /* Writer end of the SEQPACKET pair (borrowed) */
    Db      *db;         /* the Writer's own connection (borrowed) */
    uint32_t batch_max;
    uint32_t flush_ms;
    uint64_t flushed_msgs;    /* committed */
    uint64_t flushed_batches; /* committed */
    uint64_t dropped_msgs;    /* malformed + failed batches */
} Writer;

/* batch_max / flush_ms of 0 select the defaults. Returns WRITER_OK or
 * WRITER_ERR_ARG. */
int writer_init(Writer *w, int in_fd, Db *db, uint32_t batch_max,
                uint32_t flush_ms);

/* Run until EOF on in_fd, flushing any remaining batch before returning
 * WRITER_OK. A fatal IPC error returns WRITER_ERR_IO (the remaining batch
 * is still flushed best-effort). */
int writer_run(Writer *w);

/* Sender side: encode and send one message with MSG_DONTWAIT. Bad fields
 * -> WRITER_ERR_ARG; buffer full -> WRITER_ERR_FULL; other errors ->
 * WRITER_ERR_IO. */
int writer_send(int out_fd, const DbMessage *msg);

#endif /* CHAT_WRITER_H */

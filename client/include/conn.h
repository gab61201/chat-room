#ifndef CHAT_CLIENT_CONN_H
#define CHAT_CLIENT_CONN_H

#include <stddef.h>
#include <stdint.h>

/* Client connection + synchronous request/response (docs/client_conn.md).
 * Not thread-safe: used by a single thread before the receiver thread
 * takes over the fd. */

#define CLI_DEFAULT_TIMEOUT_MS 5000

typedef enum {
    CLI_OK              = 0,
    CLI_ERR_INVALID_ARG = -300,
    CLI_ERR_CONNECT     = -301,
    CLI_ERR_TIMEOUT     = -302,
    CLI_ERR_CLOSED      = -303,
    CLI_ERR_PROTO       = -304,
    CLI_ERR_SERVER      = -305,
    CLI_ERR_IO          = -306
} CliError;

typedef struct {
    int fd;                 /* -1 when not connected */
    uint16_t next_seq;      /* next request seq; starts at 1, skips 0 */
    int timeout_ms;         /* per-request response deadline */
    uint16_t last_err_code; /* error_code of the last OP_ERROR_RESP */
    char last_err_msg[257]; /* message of the last OP_ERROR_RESP */
} CliConn;

/* Resolves host, connects (bounded by timeout_ms) and initialises c.
 * Returns CLI_OK, CLI_ERR_INVALID_ARG or CLI_ERR_CONNECT. */
int cli_connect(CliConn *c, const char *host, uint16_t port, int timeout_ms);

/* Initialises c around an already-connected fd. */
void cli_conn_init_fd(CliConn *c, int fd, int timeout_ms);

/* Closes the fd (if any) and sets it to -1. Safe to call twice. */
void cli_close(CliConn *c);

/* Sends req_op with a fresh seq, then waits for the packet with the same
 * seq and opcode resp_op, answering OP_PING with OP_PONG meanwhile.
 * On CLI_OK the payload is copied into resp and *resp_len is set.
 * After TIMEOUT/CLOSED/PROTO/IO the connection must be closed. */
int cli_request(CliConn *c,
                uint16_t req_op, const void *req, uint32_t req_len,
                uint16_t resp_op,
                uint8_t *resp, size_t resp_cap, uint32_t *resp_len);

#endif /* CHAT_CLIENT_CONN_H */

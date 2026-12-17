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

/* --- typed wrappers (docs/client_conn.md §3) ---
 * Return the server's business status (>= 0, 0 = success) or a negative
 * CliError. Outputs are written only when the status is 0. Field limits
 * (packet.md §4.3): account 1-64 B, password 1-128 B, username 1-64 B;
 * violations return CLI_ERR_INVALID_ARG without sending anything. */

#define CLI_ACCOUNT_MAX  64
#define CLI_PASSWORD_MAX 128
#define CLI_USERNAME_MAX 64

typedef struct {
    uint32_t online_users;
    uint32_t total_rooms;
    uint64_t total_requests;
} CliServerInfo;

int cli_register(CliConn *c, const char *account, const char *password,
                 const char *username, uint32_t *out_user_id);

/* username_cap must be at least CLI_USERNAME_MAX + 1. */
int cli_login(CliConn *c, const char *account, const char *password,
              uint32_t *out_user_id, char *out_username, size_t username_cap);

/* Returns CLI_OK or a negative CliError. */
int cli_server_info(CliConn *c, CliServerInfo *out);

/* Sends OP_LOGOUT (no response; the server hangs up) and closes c.
 * Returns CLI_OK or a negative CliError; c is closed either way. */
int cli_logout(CliConn *c);

/* User-facing text (English) for a business status (packet.md §4.8);
 * NULL for 0 or an unknown status. */
const char *cli_status_text(int status);

/* User-facing text (English) for a CliError; NULL for CLI_OK or an unknown
 * code. CLI_ERR_SERVER details live in last_err_code / last_err_msg. */
const char *cli_error_text(int rc);

#endif /* CHAT_CLIENT_CONN_H */

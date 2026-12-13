#ifndef CHAT_CLIENT_CONN_INTERNAL_H
#define CHAT_CLIENT_CONN_INTERNAL_H

/* Helpers shared by conn.c and link.c; not part of the public conn.h. */

#include "conn.h"

#include <stdint.h>

/* Returns the next request seq and advances c->next_seq, skipping 0
 * (reserved for server-initiated packets). */
uint16_t cli_take_seq(CliConn *c);

/* Maps a NetError / ProtoError from libchatnet to a CliError. */
int cli_map_net_error(int rc);

/* Stores an OP_ERROR_RESP body (error_code + message) in
 * c->last_err_code / c->last_err_msg; a malformed body leaves 0 / "". */
void cli_record_server_error(CliConn *c, const uint8_t *p, uint32_t len);

#endif /* CHAT_CLIENT_CONN_INTERNAL_H */

#ifndef CHAT_CLIENT_CHAT_H
#define CHAT_CLIENT_CHAT_H

#include "conn.h"
#include "link.h"

#include <stddef.h>
#include <stdint.h>

/* Room, message and history requests over a CliLink, plus push / error
 * payload parsing (docs/client_chat.md). Request functions return the
 * server's business status (>= 0) or a negative CliError; outputs are
 * written only when the status is 0. */

#define CLI_ROOM_NAME_MAX 64
#define CLI_ROOM_PASS_MAX 128
#define CLI_KEYWORD_MAX   64
#define CLI_CONTENT_MAX   4096
#define CLI_HISTORY_MAX   200

typedef struct {
    uint32_t room_id;
    char name[CLI_ROOM_NAME_MAX + 1];
    uint32_t member_count;
    uint8_t is_private;
} CliRoom;

typedef struct {
    uint32_t room_id;
    char sender[CLI_USERNAME_MAX + 1];
    uint64_t ts_ms;
    char content[CLI_CONTENT_MAX + 1];
} CliMessage;

int cli_room_list(CliLink *l, const char *keyword,
                  CliRoom *out, size_t cap, size_t *count);
int cli_room_create(CliLink *l, const char *name, int is_private,
                    const char *password, uint32_t *room_id);
int cli_room_join(CliLink *l, uint32_t room_id, const char *password,
                  uint32_t *member_count);
/* OP_ROOM_LEAVE has no response: returns CLI_OK or a CliError. */
int cli_room_leave(CliLink *l, uint32_t room_id);
int cli_msg_send(CliLink *l, uint32_t room_id, const char *content,
                 uint64_t *ts_ms);
/* limit 0 lets the server pick its default (50); at most 200. */
int cli_history(CliLink *l, uint32_t room_id, uint32_t limit,
                CliMessage *out, size_t cap, size_t *count);

/* Parse an OP_MSG_PUSH payload. CLI_OK or CLI_ERR_PROTO. */
int cli_parse_push(const uint8_t *p, uint32_t len, CliMessage *out);
/* Parse an OP_ERROR_RESP payload. CLI_OK or CLI_ERR_PROTO. */
int cli_parse_error(const uint8_t *p, uint32_t len, uint16_t *code,
                    char *msg, size_t msg_cap);

#endif /* CHAT_CLIENT_CHAT_H */

#ifndef CHAT_CLIENT_COMMAND_H
#define CHAT_CLIENT_COMMAND_H

#include "chat.h"

#include <stdint.h>

/* Chat input-line parser (docs/client_command.md). Pure function: turns
 * one typed line into a Command, no I/O. */

typedef enum {
    CMD_EMPTY,
    CMD_SAY,
    CMD_LIST,
    CMD_CREATE,
    CMD_JOIN,
    CMD_LEAVE,
    CMD_HISTORY,
    CMD_HELP,
    CMD_QUIT,
    CMD_ERROR
} CmdKind;

typedef struct {
    CmdKind kind;
    char text[CLI_CONTENT_MAX + 1];       /* SAY content / LIST keyword / CREATE name */
    char password[CLI_ROOM_PASS_MAX + 1]; /* CREATE / JOIN, "" when omitted */
    uint32_t number;                      /* JOIN room_id / HISTORY limit (0 = default) */
    char error[160];                      /* CMD_ERROR: message for the user */
} Command;

/* Always fills out; unused fields are "" or 0. */
void cmd_parse(const char *line, Command *out);

/* Multi-line help listing every command. */
const char *cmd_help_text(void);

#endif /* CHAT_CLIENT_COMMAND_H */

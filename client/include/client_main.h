#ifndef CHAT_CLIENT_MAIN_H
#define CHAT_CLIENT_MAIN_H

/* chat-room entry point (docs/client_main.md).
 *
 * Thin assembly layer over client/conn: argument parsing, interactive
 * input, calling cli_*, and turning results into text and exit codes.
 * Exposed as a function so the contract lives in one place; the
 * black-box test execs the built binary and never links this.
 *
 * Exit codes: 0 success, 1 request rejected (local input check or
 * business status), 2 bad arguments, 3 connection / protocol / server
 * error, 130 interrupted while reading a password. */
int chat_room_main(int argc, char **argv);

#endif /* CHAT_CLIENT_MAIN_H */

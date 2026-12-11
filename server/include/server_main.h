#ifndef CHAT_SERVER_MAIN_H
#define CHAT_SERVER_MAIN_H

/* chat-server entry point (docs/server_main.md).
 *
 * Thin assembly layer over master_start/master_run/master_stop: argument
 * parsing, log init, lifecycle and exit codes. No business logic lives
 * here. Exposed as a function (rather than doing everything in main) so
 * the black-box integration test can document the contract in one place;
 * the test itself execs the built binary and never links this.
 */

/* Parses argv, runs the server lifecycle and returns the process exit
 * code: 0 = graceful shutdown (SIGINT/SIGTERM), 1 = startup or fatal
 * runtime error, 2 = bad arguments (usage printed to stderr).
 *
 * Calls master_start, which forks the Workers: must run before any
 * other thread is created (the real main() is single-threaded). */
int chat_server_main(int argc, char **argv);

#endif /* CHAT_SERVER_MAIN_H */
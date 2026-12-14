CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -Icommon/include
LDFLAGS :=

BUILD_DIR := build

# Header dependency tracking: every object also writes a .d file listing the
# headers it included, and the include at the bottom feeds them back to make.
# Without it, editing a struct in a header (e.g. DispatchCtx, embedded in
# Worker) leaves stale objects whose field offsets disagree with freshly
# compiled tests.
DEPFLAGS := -MMD -MP
LIB_NAME  := $(BUILD_DIR)/libchatnet.a
THIRD_PARTY_DIR := third_party/sqlite
# Vendored amalgamation: build it without -Wall -Wextra -Werror.
TP_CFLAGS := -std=c11 -O2

COMMON_SRCS := common/src/protocol.c common/src/net.c common/src/log.c
COMMON_OBJS := $(patsubst common/src/%.c,$(BUILD_DIR)/common_%.o,$(COMMON_SRCS))

SERVER_SRCS := server/src/shm.c server/src/master.c server/src/worker.c server/src/session.c server/src/db.c server/src/dispatch.c server/src/writer.c
SERVER_OBJS := $(patsubst server/src/%.c,$(BUILD_DIR)/server_%.o,$(SERVER_SRCS))
# Full dependency closure for tests linking master/worker objects: master
# and worker now pull in db, dispatch, session, vendored sqlite and
# libchatnet (net/protocol).
SERVER_TEST_OBJS := $(BUILD_DIR)/server_master.o $(BUILD_DIR)/server_worker.o $(BUILD_DIR)/server_shm.o $(BUILD_DIR)/server_session.o $(BUILD_DIR)/server_db.o $(BUILD_DIR)/server_dispatch.o $(BUILD_DIR)/server_writer.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME)
SERVER_TEST_LDLIBS := -lcrypt -lm -ldl -pthread

TEST_BINS := $(BUILD_DIR)/test_protocol $(BUILD_DIR)/test_net $(BUILD_DIR)/test_log $(BUILD_DIR)/test_shm $(BUILD_DIR)/test_master $(BUILD_DIR)/test_worker $(BUILD_DIR)/test_session $(BUILD_DIR)/test_db $(BUILD_DIR)/test_dispatch $(BUILD_DIR)/test_writer $(BUILD_DIR)/test_server_main

.PHONY: all test clean

all: $(LIB_NAME) $(BUILD_DIR)/chat-server

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/common_%.o: common/src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(LIB_NAME): $(COMMON_OBJS)
	ar rcs $@ $^

$(BUILD_DIR)/server_%.o: server/src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -Iserver/include -c $< -o $@

$(BUILD_DIR)/test_%: tests/test_%.c $(LIB_NAME) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< $(LIB_NAME) $(LDFLAGS) -o $@

$(BUILD_DIR)/test_shm: tests/test_shm.c $(SERVER_TEST_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(SERVER_TEST_OBJS) $(LDFLAGS) $(SERVER_TEST_LDLIBS) -o $@

$(BUILD_DIR)/test_master: tests/test_master.c $(SERVER_TEST_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(SERVER_TEST_OBJS) $(LDFLAGS) $(SERVER_TEST_LDLIBS) -o $@

$(BUILD_DIR)/test_worker: tests/test_worker.c $(SERVER_TEST_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(SERVER_TEST_OBJS) $(LDFLAGS) $(SERVER_TEST_LDLIBS) -o $@

$(BUILD_DIR)/test_session: tests/test_session.c $(BUILD_DIR)/server_session.o | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include $< $(BUILD_DIR)/server_session.o $(LDFLAGS) -o $@

# Vendored SQLite amalgamation (docs/db.md §2.1 option B).
$(BUILD_DIR)/third_party_sqlite.o: $(THIRD_PARTY_DIR)/sqlite3.c | $(BUILD_DIR)
	$(CC) $(TP_CFLAGS) -c $< -o $@

$(BUILD_DIR)/server_db.o: server/src/db.c $(THIRD_PARTY_DIR)/sqlite3.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) -c $< -o $@

$(BUILD_DIR)/test_db: tests/test_db.c $(BUILD_DIR)/server_db.o $(BUILD_DIR)/third_party_sqlite.o | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(BUILD_DIR)/server_db.o $(BUILD_DIR)/third_party_sqlite.o $(LDFLAGS) -lcrypt -lm -ldl -o $@

# Business dispatch: needs db + shm + session objects (shm needs -pthread)
# plus libchatnet.a for net_send_packet/net_recv_packet.
$(BUILD_DIR)/test_dispatch: tests/test_dispatch.c $(BUILD_DIR)/server_dispatch.o $(BUILD_DIR)/server_writer.o $(BUILD_DIR)/server_db.o $(BUILD_DIR)/server_shm.o $(BUILD_DIR)/server_session.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(BUILD_DIR)/server_dispatch.o $(BUILD_DIR)/server_writer.o $(BUILD_DIR)/server_db.o $(BUILD_DIR)/server_shm.o $(BUILD_DIR)/server_session.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME) $(LDFLAGS) -lcrypt -lm -ldl -pthread -o $@

# Writer loop: needs the db module and vendored sqlite; threads in the test.
$(BUILD_DIR)/test_writer: tests/test_writer.c $(BUILD_DIR)/server_writer.o $(BUILD_DIR)/server_db.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(BUILD_DIR)/server_writer.o $(BUILD_DIR)/server_db.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME) $(LDFLAGS) -lcrypt -lm -ldl -pthread -o $@

# The chat-server binary: master + worker + dispatch + db + vendored sqlite.
$(BUILD_DIR)/chat-server: server/src/main.c $(SERVER_TEST_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(SERVER_TEST_OBJS) $(LDFLAGS) $(SERVER_TEST_LDLIBS) -o $@

# Black-box integration test: execs the real binary, links only libchatnet.
$(BUILD_DIR)/test_server_main: tests/test_server_main.c $(BUILD_DIR)/chat-server $(BUILD_DIR)/server_db.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -I$(THIRD_PARTY_DIR) $< $(BUILD_DIR)/server_db.o $(BUILD_DIR)/third_party_sqlite.o $(LIB_NAME) $(LDFLAGS) -lcrypt -lm -ldl -o $@

test: $(TEST_BINS)
	./$(BUILD_DIR)/test_protocol
	./$(BUILD_DIR)/test_net
	./$(BUILD_DIR)/test_log
	./$(BUILD_DIR)/test_shm
	./$(BUILD_DIR)/test_master
	./$(BUILD_DIR)/test_worker
	./$(BUILD_DIR)/test_session
	./$(BUILD_DIR)/test_db
	./$(BUILD_DIR)/test_dispatch
	./$(BUILD_DIR)/test_writer
	./$(BUILD_DIR)/test_server_main

clean:
	rm -rf $(BUILD_DIR)

-include $(wildcard $(BUILD_DIR)/*.d)

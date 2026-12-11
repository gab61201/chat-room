CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -Icommon/include
LDFLAGS :=

BUILD_DIR := build
LIB_NAME  := $(BUILD_DIR)/libchatnet.a

COMMON_SRCS := common/src/protocol.c common/src/net.c common/src/log.c
COMMON_OBJS := $(patsubst common/src/%.c,$(BUILD_DIR)/common_%.o,$(COMMON_SRCS))

SERVER_SRCS := server/src/shm.c server/src/master.c server/src/worker.c server/src/session.c
SERVER_OBJS := $(patsubst server/src/%.c,$(BUILD_DIR)/server_%.o,$(SERVER_SRCS))

TEST_BINS := $(BUILD_DIR)/test_protocol $(BUILD_DIR)/test_net $(BUILD_DIR)/test_log $(BUILD_DIR)/test_shm $(BUILD_DIR)/test_master $(BUILD_DIR)/test_worker $(BUILD_DIR)/test_session

.PHONY: all test clean

all: $(LIB_NAME)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/common_%.o: common/src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB_NAME): $(COMMON_OBJS)
	ar rcs $@ $^

$(BUILD_DIR)/server_%.o: server/src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include -c $< -o $@

$(BUILD_DIR)/test_%: tests/test_%.c $(LIB_NAME) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< $(LIB_NAME) $(LDFLAGS) -o $@

$(BUILD_DIR)/test_shm: tests/test_shm.c $(SERVER_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include $< $(SERVER_OBJS) $(LDFLAGS) -pthread -o $@

$(BUILD_DIR)/test_master: tests/test_master.c $(SERVER_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include $< $(SERVER_OBJS) $(LDFLAGS) -pthread -o $@

$(BUILD_DIR)/test_worker: tests/test_worker.c $(SERVER_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include $< $(SERVER_OBJS) $(LDFLAGS) -pthread -o $@

$(BUILD_DIR)/test_session: tests/test_session.c $(BUILD_DIR)/server_session.o | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iserver/include $< $(BUILD_DIR)/server_session.o $(LDFLAGS) -o $@

test: $(TEST_BINS)
	./$(BUILD_DIR)/test_protocol
	./$(BUILD_DIR)/test_net
	./$(BUILD_DIR)/test_log
	./$(BUILD_DIR)/test_shm
	./$(BUILD_DIR)/test_master
	./$(BUILD_DIR)/test_worker
	./$(BUILD_DIR)/test_session

clean:
	rm -rf $(BUILD_DIR)

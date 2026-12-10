CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -Icommon/include
LDFLAGS :=

BUILD_DIR := build
LIB_NAME  := $(BUILD_DIR)/libchatnet.a

COMMON_SRCS := common/src/protocol.c
COMMON_OBJS := $(patsubst common/src/%.c,$(BUILD_DIR)/common_%.o,$(COMMON_SRCS))

TEST_BIN := $(BUILD_DIR)/test_protocol

.PHONY: all test clean

all: $(LIB_NAME)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/common_%.o: common/src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB_NAME): $(COMMON_OBJS)
	ar rcs $@ $^

$(TEST_BIN): tests/test_protocol.c $(LIB_NAME) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< $(LIB_NAME) $(LDFLAGS) -o $@

test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)

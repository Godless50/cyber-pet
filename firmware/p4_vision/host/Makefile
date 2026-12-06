CXX := g++
CC  := gcc

CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti
CFLAGS   := -std=c99 -O2 -Wall -Wextra -Werror
LDFLAGS  := -lm

REPO := ../../..

INCLUDES := \
	-I../main \
	-I$(REPO)/components/cp_proto/include \
	-I$(REPO)/components/cp_harness/include \
	-I$(REPO)/third_party/cjson

C_SRCS := \
	$(REPO)/components/cp_proto/src/cp_proto.c \
	$(REPO)/components/cp_harness/src/cph_contract.c \
	$(REPO)/components/cp_harness/src/cph_speech_stream.c \
	$(REPO)/components/cp_harness/src/cph_utf8.c \
	$(REPO)/components/cp_harness/src/cph_util.c \
	$(REPO)/third_party/cjson/cJSON.c

BUILD_DIR := build
C_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(notdir $(C_SRCS)))

.PHONY: all test clean

all: $(BUILD_DIR)/test_and_bench_p4_vision

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/cp_proto.o: $(REPO)/components/cp_proto/src/cp_proto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cJSON.o: $(REPO)/third_party/cjson/cJSON.c | $(BUILD_DIR)
	$(CC) -std=c99 -O2 $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_%.o: $(REPO)/components/cp_harness/src/cph_%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_and_bench_p4_vision.o: test_and_bench_p4_vision.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_and_bench_p4_vision: $(C_OBJS) $(BUILD_DIR)/test_and_bench_p4_vision.o
	$(CXX) $^ -o $@ $(LDFLAGS)

test: all
	./$(BUILD_DIR)/test_and_bench_p4_vision

clean:
	rm -rf $(BUILD_DIR)

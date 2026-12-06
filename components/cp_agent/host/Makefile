CXX := g++
CC  := gcc

CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined
CFLAGS   := -std=c99 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS  := -fsanitize=address,undefined

REPO := ../../..

INCLUDES := \
	-I../include \
	-I$(REPO)/components/cp_proto/include \
	-I$(REPO)/components/cp_harness/include \
	-I$(REPO)/third_party/cjson

BUILD_DIR := build

.PHONY: all test clean

all: $(BUILD_DIR)/test_and_bench_cp_agent

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/cp_proto.o: $(REPO)/components/cp_proto/src/cp_proto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_prompt.o: $(REPO)/components/cp_harness/src/cph_prompt.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_contract.o: $(REPO)/components/cp_harness/src/cph_contract.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_speech_stream.o: $(REPO)/components/cp_harness/src/cph_speech_stream.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_utf8.o: $(REPO)/components/cp_harness/src/cph_utf8.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_util.o: $(REPO)/components/cp_harness/src/cph_util.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cJSON.o: $(REPO)/third_party/cjson/cJSON.c | $(BUILD_DIR)
	$(CC) -std=c99 -O2 -g -fsanitize=address,undefined $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cp_agent.o: ../src/cp_agent.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_and_bench_cp_agent.o: test_and_bench_cp_agent.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_and_bench_cp_agent: \
		$(BUILD_DIR)/cp_proto.o \
		$(BUILD_DIR)/cph_prompt.o \
		$(BUILD_DIR)/cph_contract.o \
		$(BUILD_DIR)/cph_speech_stream.o \
		$(BUILD_DIR)/cph_utf8.o \
		$(BUILD_DIR)/cph_util.o \
		$(BUILD_DIR)/cJSON.o \
		$(BUILD_DIR)/cp_agent.o \
		$(BUILD_DIR)/test_and_bench_cp_agent.o
	$(CXX) $^ -o $@ $(LDFLAGS)

test: all
	./$(BUILD_DIR)/test_and_bench_cp_agent

clean:
	rm -rf $(BUILD_DIR)

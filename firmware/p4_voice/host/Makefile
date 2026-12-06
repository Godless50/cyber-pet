CXX := g++
CC  := gcc

CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined
CFLAGS   := -std=c99 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS  := -fsanitize=address,undefined -lm

REPO := ../../..

INCLUDES := \
	-I../main \
	-I$(REPO)/components/cp_proto/include \
	-I$(REPO)/components/cp_harness/include \
	-I$(REPO)/third_party/cjson

C_SRCS := \
	$(REPO)/components/cp_proto/src/cp_proto.c \
	$(REPO)/components/cp_harness/src/cph_adapter_anthropic.c \
	$(REPO)/components/cp_harness/src/cph_adapter_openai.c \
	$(REPO)/components/cp_harness/src/cph_audio.c \
	$(REPO)/components/cp_harness/src/cph_contract.c \
	$(REPO)/components/cp_harness/src/cph_harness.c \
	$(REPO)/components/cp_harness/src/cph_prompt.c \
	$(REPO)/components/cp_harness/src/cph_provider.c \
	$(REPO)/components/cp_harness/src/cph_speech_stream.c \
	$(REPO)/components/cp_harness/src/cph_sse.c \
	$(REPO)/components/cp_harness/src/cph_stt.c \
	$(REPO)/components/cp_harness/src/cph_stt_stream.c \
	$(REPO)/components/cp_harness/src/cph_ws.c \
	$(REPO)/components/cp_harness/src/cph_tts.c \
	$(REPO)/components/cp_harness/src/cph_utf8.c \
	$(REPO)/components/cp_harness/src/cph_util.c \
	$(REPO)/third_party/cjson/cJSON.c

BUILD_DIR := build
C_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(notdir $(C_SRCS)))

.PHONY: all test bench clean

all: $(BUILD_DIR)/test_p4_voice_core

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/cp_proto.o: $(REPO)/components/cp_proto/src/cp_proto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cJSON.o: $(REPO)/third_party/cjson/cJSON.c | $(BUILD_DIR)
	$(CC) -std=c99 -O2 -g -fsanitize=address,undefined $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cph_%.o: $(REPO)/components/cp_harness/src/cph_%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_p4_voice_core.o: test_p4_voice_core.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_p4_voice_core: $(C_OBJS) $(BUILD_DIR)/test_p4_voice_core.o
	$(CXX) $^ -o $@ $(LDFLAGS)

test: all
	./$(BUILD_DIR)/test_p4_voice_core

clean:
	rm -rf $(BUILD_DIR)

$(BUILD_DIR)/bench_p4_voice.o: bench_p4_voice.cpp | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/bench_p4_voice: $(C_OBJS) $(BUILD_DIR)/bench_p4_voice.o
	$(CXX) $^ -o $@ -fsanitize=address,undefined -lm

bench: $(BUILD_DIR)/bench_p4_voice
	./$(BUILD_DIR)/bench_p4_voice

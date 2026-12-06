CXX := g++
CC  := gcc

CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined
CFLAGS   := -std=c99 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS  := -fsanitize=address,undefined -lm

REPO := ../../..

INCLUDES := \
	-I../include \
	-I$(REPO)/components/cp_proto/include \
	-I$(REPO)/components/cp_control/include

BUILD_DIR := build

.PHONY: all test clean

all: $(BUILD_DIR)/test_and_bench_cp_motion

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/cp_proto.o: $(REPO)/components/cp_proto/src/cp_proto.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cp_%.o: $(REPO)/components/cp_control/src/cp_%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/cp_motion.o: ../src/cp_motion.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_and_bench_cp_motion.o: test_and_bench_cp_motion.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD_DIR)/test_and_bench_cp_motion: \
		$(BUILD_DIR)/cp_proto.o \
		$(BUILD_DIR)/cp_ctl_common.o \
		$(BUILD_DIR)/cp_battery.o \
		$(BUILD_DIR)/cp_throttle.o \
		$(BUILD_DIR)/cp_steering.o \
		$(BUILD_DIR)/cp_supervisor.o \
		$(BUILD_DIR)/cp_motion.o \
		$(BUILD_DIR)/test_and_bench_cp_motion.o
	$(CXX) $^ -o $@ $(LDFLAGS)

test: all
	./$(BUILD_DIR)/test_and_bench_cp_motion

clean:
	rm -rf $(BUILD_DIR)

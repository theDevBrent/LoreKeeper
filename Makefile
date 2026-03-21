CXX ?= c++
CXXFLAGS ?= -std=c++20 -Wall -Wextra -pedantic -pthread

BUILD_DIR := build
TEST_BIN := $(BUILD_DIR)/thread_safety_test

.PHONY: test clean

test: $(TEST_BIN)
	./$(TEST_BIN)

$(TEST_BIN): tests/thread_safety_test.cpp lore_keeper.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)

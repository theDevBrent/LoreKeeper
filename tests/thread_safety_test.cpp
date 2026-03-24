// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Second Thief Studios

#include "lore_keeper.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

void reset_logger_state() {
  LK::log_running.store(false, std::memory_order_relaxed);
  LK::log_head.store(0, std::memory_order_relaxed);
  LK::log_tail.store(0, std::memory_order_relaxed);
  LK::log_dropped_count.store(0, std::memory_order_relaxed);
  LK::log_reported_dropped_count.store(0, std::memory_order_relaxed);
  LK::log_filter_mask.store(0xffffffffu, std::memory_order_relaxed);
  LK::intern_ptr.store(0, std::memory_order_relaxed);
  LK::log_clear_output_file();

  for (LK::LogEntry &entry : LK::log_buffer) {
    entry.ready.store(false, std::memory_order_relaxed);
    entry.level = 0;
    entry.file = nullptr;
    entry.line = 0;
    entry.format = nullptr;
    entry.arg_size = 0;
    entry.args[0] = '\0';
  }
}

bool check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    return false;
  }
  return true;
}

bool test_multi_producer_enqueue() {
  reset_logger_state();

  constexpr int producer_count = 4;
  constexpr int messages_per_producer = 32;
  constexpr uint64_t expected_entries = producer_count * messages_per_producer;

  std::vector<std::thread> producers;
  producers.reserve(producer_count);

  for (int thread_index = 0; thread_index < producer_count; ++thread_index) {
    producers.emplace_back([thread_index]() {
      for (int message_index = 0; message_index < messages_per_producer;
           ++message_index) {
        LK::_log_push_internal(LK::LEVEL_INFO, __FILE__, __LINE__,
                               "thread=%d message=%d", thread_index,
                               message_index);
      }
    });
  }

  for (std::thread &producer : producers) {
    producer.join();
  }

  if (!check(LK::log_head.load(std::memory_order_acquire) == expected_entries,
             "all producers should reserve unique queue slots")) {
    return false;
  }

  if (!check(LK::log_tail.load(std::memory_order_acquire) == 0,
             "consumer should not advance before draining")) {
    return false;
  }

  std::set<std::string> unique_messages;
  for (uint64_t entry_index = 0; entry_index < expected_entries;
       ++entry_index) {
    LK::LogEntry &entry = LK::log_buffer[entry_index % MAX_LOG_ENTRIES];
    if (!check(entry.ready.load(std::memory_order_acquire),
               "each reserved entry should be published")) {
      return false;
    }

    unique_messages.emplace(reinterpret_cast<char *>(entry.args));
  }

  if (!check(unique_messages.size() == expected_entries,
             "messages should not be overwritten by concurrent producers")) {
    return false;
  }

  LK::log_update();

  if (!check(LK::log_tail.load(std::memory_order_acquire) == expected_entries,
             "consumer should drain all published entries")) {
    return false;
  }

  for (uint64_t entry_index = 0; entry_index < expected_entries;
       ++entry_index) {
    LK::LogEntry &entry = LK::log_buffer[entry_index % MAX_LOG_ENTRIES];
    if (!check(!entry.ready.load(std::memory_order_acquire),
               "consumer should recycle each slot after draining")) {
      return false;
    }
  }

  return true;
}

bool test_concurrent_initialize() {
  reset_logger_state();

  constexpr int caller_count = 16;
  std::vector<std::thread> callers;
  callers.reserve(caller_count);

  for (int i = 0; i < caller_count; ++i) {
    callers.emplace_back([]() { LK::log_initialize(); });
  }

  for (std::thread &caller : callers) {
    caller.join();
  }

  if (!check(LK::log_running.load(std::memory_order_acquire),
             "logger should be running after concurrent initialization")) {
    return false;
  }

  LK::log_shutdown();

  return check(!LK::log_running.load(std::memory_order_acquire),
               "logger should stop cleanly after shutdown");
}

bool test_priority_reserve_and_drop_count() {
  reset_logger_state();

  constexpr uint64_t low_priority_capacity =
      MAX_LOG_ENTRIES - LOG_RESERVED_PRIORITY_SLOTS;

  for (uint64_t i = 0; i < low_priority_capacity; ++i) {
    LK::_log_push_internal(LK::LEVEL_INFO, __FILE__, __LINE__, "info-%llu",
                           (unsigned long long)i);
  }

  if (!check(LK::log_head.load(std::memory_order_acquire) ==
                 low_priority_capacity,
             "info logs should fill only the non-reserved portion")) {
    return false;
  }

  LK::_log_push_internal(LK::LEVEL_INFO, __FILE__, __LINE__, "info-drop");

  if (!check(LK::log_head.load(std::memory_order_acquire) ==
                 low_priority_capacity,
             "info logs should be dropped once reserved capacity is reached")) {
    return false;
  }

  if (!check(LK::log_dropped_count.load(std::memory_order_acquire) == 1,
             "dropping a low-priority log should increment the counter")) {
    return false;
  }

  LK::_log_push_internal(LK::LEVEL_WARN, __FILE__, __LINE__, "warn-kept");
  LK::_log_push_internal(LK::LEVEL_ERROR, __FILE__, __LINE__, "error-kept");

  if (!check(LK::log_head.load(std::memory_order_acquire) ==
                 low_priority_capacity + 2,
             "warning and error logs should use reserved queue slots")) {
    return false;
  }

  const LK::LogEntry &warn_entry =
      LK::log_buffer[low_priority_capacity % MAX_LOG_ENTRIES];
  const LK::LogEntry &error_entry =
      LK::log_buffer[(low_priority_capacity + 1) % MAX_LOG_ENTRIES];

  if (!check(warn_entry.ready.load(std::memory_order_acquire) &&
                 std::string(reinterpret_cast<const char *>(warn_entry.args)) ==
                     "warn-kept",
             "warning log should be retained in reserved space")) {
    return false;
  }

  if (!check(error_entry.ready.load(std::memory_order_acquire) &&
                 std::string(reinterpret_cast<const char *>(
                     error_entry.args)) == "error-kept",
             "error log should be retained in reserved space")) {
    return false;
  }

  for (uint64_t i = LK::log_head.load(std::memory_order_acquire);
       i < MAX_LOG_ENTRIES; ++i) {
    LK::_log_push_internal(LK::LEVEL_WARN, __FILE__, __LINE__, "warn-fill-%llu",
                           (unsigned long long)i);
  }

  if (!check(
          LK::log_head.load(std::memory_order_acquire) == MAX_LOG_ENTRIES,
          "high-priority logs should be able to fill the queue completely")) {
    return false;
  }

  LK::_log_push_internal(LK::LEVEL_ERROR, __FILE__, __LINE__, "error-drop");

  if (!check(LK::log_dropped_count.load(std::memory_order_acquire) == 2,
             "dropping a full-queue high-priority log should increment the "
             "counter")) {
    return false;
  }

  if (!check(LK::log_reported_dropped_count.load(std::memory_order_acquire) ==
                 0,
             "drop reports should not advance until the consumer flushes")) {
    return false;
  }

  return true;
}

bool test_file_output_sink() {
  reset_logger_state();

  namespace fs = std::filesystem;

  const fs::path log_path =
      fs::temp_directory_path() / "lore_keeper_file_sink_test.log";
  std::error_code remove_error;
  fs::remove(log_path, remove_error);

  if (!check(LK::log_set_output_file(log_path.string().c_str()),
             "logger should open an output file")) {
    return false;
  }

  LK::_log_push_internal(LK::LEVEL_INFO, __FILE__, __LINE__, "file-info");
  LK::_log_push_internal(LK::LEVEL_WARN, __FILE__, __LINE__, "file-warn");
  LK::log_update();
  LK::log_clear_output_file();

  std::ifstream log_stream(log_path);
  if (!check(log_stream.is_open(), "test log file should be readable")) {
    fs::remove(log_path, remove_error);
    return false;
  }

  std::string contents((std::istreambuf_iterator<char>(log_stream)),
                       std::istreambuf_iterator<char>());

  if (!check(contents.find("[INFO]") != std::string::npos &&
                  contents.find("file-info") != std::string::npos,
              "file sink should persist info messages")) {
    fs::remove(log_path, remove_error);
    return false;
  }

  if (!check(contents.find("[WARN]") != std::string::npos &&
                  contents.find("file-warn") != std::string::npos,
              "file sink should persist warning messages")) {
    fs::remove(log_path, remove_error);
    return false;
  }

  const std::regex timestamped_line_pattern(
      R"(\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\] \[(INFO|WARN)\])");
  if (!check(std::regex_search(contents, timestamped_line_pattern),
             "file sink output should include timestamps")) {
    fs::remove(log_path, remove_error);
    return false;
  }

  if (!check(contents.find("tests/thread_safety_test.cpp") == std::string::npos,
             "file names should be hidden by default")) {
    fs::remove(log_path, remove_error);
    return false;
  }

  fs::remove(log_path, remove_error);
  return true;
}

} // namespace

int main() {
  if (!test_multi_producer_enqueue()) {
    return 1;
  }

  if (!test_concurrent_initialize()) {
    return 1;
  }

  if (!test_priority_reserve_and_drop_count()) {
    return 1;
  }

  if (!test_file_output_sink()) {
    return 1;
  }

  std::cout << "thread safety tests passed\n";
  return 0;
}

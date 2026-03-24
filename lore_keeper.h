// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Second Thief Studios

#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <source_location>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <thread>
#include <time.h>
#include <utility>

// Fixed queue capacity for pending log entries.
#define MAX_LOG_ENTRIES 1024
// Max formatted message length stored per entry, including the null terminator.
#define MAX_ARG_BUFFER 128
// Storage used by LK::INTERN() for stable string pointers without heap allocation.
#define INTERN_POOL_SIZE (1024 * 64)

// Number of queue slots kept available for warnings and errors.
#ifndef LOG_RESERVED_PRIORITY_SLOTS
#define LOG_RESERVED_PRIORITY_SLOTS 64
#endif

namespace LK {

// Runtime log level flags used by log_filter_mask.
enum LogLevel : uint32_t {
  LEVEL_INFO = (1 << 0),
  LEVEL_WARN = (1 << 1),
  LEVEL_ERROR = (1 << 2),
  LEVEL_VERBOSE = (1 << 3),
  LEVEL_AI = (1 << 4)
};

struct LogEntry {
  std::atomic<bool> ready{false};
  uint32_t level;
  const char *file;
  int line;
  const char *format;
  uint8_t args[MAX_ARG_BUFFER];
  uint32_t arg_size;
};

// Enable or disable log levels at runtime by combining LogLevel flags.
inline std::atomic<uint32_t> log_filter_mask{0xffffffff};
// Total number of log attempts dropped because the queue was full.
// Useful for telemetry or debugging bursty logging behavior.
inline std::atomic<uint64_t> log_dropped_count{0};
inline std::atomic<uint64_t> log_head{0};
inline std::atomic<uint64_t> log_tail{0};
inline std::atomic<uint64_t> log_reported_dropped_count{0};
inline std::atomic<bool> log_running{false};
inline LogEntry log_buffer[MAX_LOG_ENTRIES];
inline char intern_pool[INTERN_POOL_SIZE];
inline std::atomic<uint32_t> intern_ptr{0};
inline std::mutex log_output_mutex;
inline FILE *log_output_file = nullptr;
inline bool log_output_file_owned = false;
inline std::thread log_thread;

// Internal helpers are implementation details and should not be called
// directly.
inline bool _log_is_high_priority(uint32_t level) { return level == LEVEL_WARN || level == LEVEL_ERROR; }

inline const char *_level_name(uint32_t level) {
  return (level == LEVEL_ERROR)     ? "ERROR"
         : (level == LEVEL_WARN)    ? "WARN"
         : (level == LEVEL_VERBOSE) ? "VERBOSE"
         : (level == LEVEL_AI)      ? "AI"
                                    : "INFO";
}

inline constexpr bool _log_show_file_name() {
#ifdef LOG_FILE_NAME
  return true;
#else
  return false;
#endif
}

inline void _log_format_timestamp(char *buffer, size_t size) {
  const auto now = std::chrono::system_clock::now();
  const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
  const time_t current_time = std::chrono::system_clock::to_time_t(now);

  tm local_time{};
#if defined(_WIN32)
  localtime_s(&local_time, &current_time);
#else
  localtime_r(&current_time, &local_time);
#endif

  snprintf(buffer, size, "%04d-%02d-%02d %02d:%02d:%02d.%03lld", local_time.tm_year + 1900, local_time.tm_mon + 1,
           local_time.tm_mday, local_time.tm_hour, local_time.tm_min, local_time.tm_sec,
           (long long)milliseconds.count());
}

inline const char *_log_intern_string(const char *str) {
  if (!str)
    return "NULL";

  size_t len = strlen(str) + 1;
  uint32_t offset = intern_ptr.fetch_add((uint32_t)len);

  if (offset + len >= INTERN_POOL_SIZE)
    return "INTERN_OVERFLOW";

  char *dest = &intern_pool[offset];
  memcpy(dest, str, len);
  return dest;
}

inline void _log_close_output_file_locked() {
  if (!log_output_file)
    return;

  fflush(log_output_file);

  if (log_output_file_owned)
    fclose(log_output_file);

  log_output_file = nullptr;
  log_output_file_owned = false;
}

// Enable append-mode file output. Returns false if the file cannot be opened.
inline bool log_set_output_file(const char *path) {
  if (!path)
    return false;

  FILE *file = fopen(path, "ab");
  if (!file)
    return false;

  setvbuf(file, nullptr, _IOFBF, BUFSIZ);

  std::lock_guard<std::mutex> lock(log_output_mutex);
  _log_close_output_file_locked();
  log_output_file = file;
  log_output_file_owned = true;
  return true;
}

// Disable file mirroring and close the currently open output file, if any.
inline void log_clear_output_file() {
  std::lock_guard<std::mutex> lock(log_output_mutex);
  _log_close_output_file_locked();
}

inline void _log_write_formatted_line(FILE *stream, const char *timestamp, const char *level, const char *file,
                                      int line, const char *message) {
  if (_log_show_file_name()) {
    fprintf(stream, "[%s] [%s] %s:%d | %s\n", timestamp, level, file, line, message);
    return;
  }

  fprintf(stream, "[%s] [%s] %s\n", timestamp, level, message);
}

inline void _log_write_line(const char *level, const char *file, int line, const char *message) {
  char timestamp[32];
  _log_format_timestamp(timestamp, sizeof(timestamp));

  std::lock_guard<std::mutex> lock(log_output_mutex);

  _log_write_formatted_line(stdout, timestamp, level, file, line, message);

  if (log_output_file) {
    _log_write_formatted_line(log_output_file, timestamp, level, file, line, message);
  }
}

inline void _log_write_logger_warning(const char *message) {
  char timestamp[32];
  _log_format_timestamp(timestamp, sizeof(timestamp));

  std::lock_guard<std::mutex> lock(log_output_mutex);

  fprintf(stdout, "[%s] [WARN] logger | %s\n", timestamp, message);

  if (log_output_file) {
    fprintf(log_output_file, "[%s] [WARN] logger | %s\n", timestamp, message);
  }
}

template <typename... Args>
inline void _log_push_internal(uint32_t level, const char *file, int line, const char *fmt, Args &&...args) {
  const uint64_t reserved_slots =
      (LOG_RESERVED_PRIORITY_SLOTS < MAX_LOG_ENTRIES) ? LOG_RESERVED_PRIORITY_SLOTS : (MAX_LOG_ENTRIES - 1);
  const bool high_priority = _log_is_high_priority(level);

  uint64_t head = 0;
  while (true) {
    head = log_head.load(std::memory_order_relaxed);
    uint64_t tail = log_tail.load(std::memory_order_acquire);
    uint64_t occupancy = head - tail;

    if (occupancy >= MAX_LOG_ENTRIES) {
      log_dropped_count.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    if (!high_priority && occupancy >= MAX_LOG_ENTRIES - reserved_slots) {
      log_dropped_count.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    if (log_head.compare_exchange_weak(head, head + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
      break;
    }
  }

  LogEntry &entry = log_buffer[head % MAX_LOG_ENTRIES]{.level = level, .file = file, .line = line, .format = fmt};
  // entry.level = level;
  // entry.file = file;
  // entry.line = line;
  // entry.format = fmt;

  int written = 0;
  if constexpr (sizeof...(Args) == 0) {
    written = snprintf((char *)entry.args, MAX_ARG_BUFFER, "%s", fmt);
  } else {
    written = snprintf((char *)entry.args, MAX_ARG_BUFFER, fmt, std::forward<Args>(args)...);
  }

  if (written < 0) {
    entry.arg_size = 0;
    entry.args[0] = '\0';
  } else {
    entry.arg_size = (uint32_t)((written >= MAX_ARG_BUFFER) ? (MAX_ARG_BUFFER - 1) : written);
  }

  entry.ready.store(true, std::memory_order_release);
}

template <typename... Args>
inline void _log_dispatch(uint32_t level, const std::source_location &location, const char *fmt, Args &&...args) {
  if (!(log_filter_mask.load(std::memory_order_relaxed) & level))
    return;

  _log_push_internal(level, location.file_name(), (int)location.line(), fmt, std::forward<Args>(args)...);
}

// Store a string in the internal pool and return a stable pointer.
inline const char *INTERN(const char *str) { return _log_intern_string(str); }

#ifndef NDEBUG
// Log an informational message.
template <typename... Args> inline void LOG_INFO(const char *fmt, Args &&...args) {
  _log_dispatch(LEVEL_INFO, std::source_location::current(), fmt, std::forward<Args>(args)...);
}

// Log a warning message.
template <typename... Args> inline void LOG_WARN(const char *fmt, Args &&...args) {
  _log_dispatch(LEVEL_WARN, std::source_location::current(), fmt, std::forward<Args>(args)...);
}

// Log an error message.
template <typename... Args> inline void LOG_ERROR(const char *fmt, Args &&...args) {
  _log_dispatch(LEVEL_ERROR, std::source_location::current(), fmt, std::forward<Args>(args)...);
}

// Log a verbose/debug-style message.
template <typename... Args> inline void LOG_VERBOSE(const char *fmt, Args &&...args) {
  _log_dispatch(LEVEL_VERBOSE, std::source_location::current(), fmt, std::forward<Args>(args)...);
}

// Log an AI/system-specific message.
template <typename... Args> inline void LOG_AI(const char *fmt, Args &&...args) {
  _log_dispatch(LEVEL_AI, std::source_location::current(), fmt, std::forward<Args>(args)...);
}
#else
template <typename... Args> inline void LOG_INFO(const char *, Args &&...) {}
template <typename... Args> inline void LOG_WARN(const char *, Args &&...) {}
template <typename... Args> inline void LOG_ERROR(const char *, Args &&...) {}
template <typename... Args> inline void LOG_VERBOSE(const char *, Args &&...) {}
template <typename... Args> inline void LOG_AI(const char *, Args &&...) {}
#endif

// Flush queued logs immediately on the calling thread.
// Most users should rely on the background thread started by log_initialize().
inline void log_update() {
  uint64_t tail = log_tail.load(std::memory_order_relaxed);

  while (true) {
    uint64_t head = log_head.load(std::memory_order_acquire);
    if (tail == head)
      break;

    LogEntry &entry = log_buffer[tail % MAX_LOG_ENTRIES];
    if (!entry.ready.load(std::memory_order_acquire))
      break;

    _log_write_line(_level_name(entry.level), entry.file, entry.line, (char *)entry.args);

    entry.ready.store(false, std::memory_order_release);
    ++tail;
    log_tail.store(tail, std::memory_order_release);
  }

  uint64_t dropped = log_dropped_count.load(std::memory_order_acquire);
  uint64_t reported = log_reported_dropped_count.load(std::memory_order_relaxed);
  if (dropped > reported && log_reported_dropped_count.compare_exchange_strong(
                                reported, dropped, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    char dropped_message[64];
    snprintf(dropped_message, sizeof(dropped_message), "dropped %llu log messages",
             (unsigned long long)(dropped - reported));
    _log_write_logger_warning(dropped_message);
  }
}

// Start the background thread that drains queued logs to stdout and the
// optional file sink.
inline void log_initialize() {
  bool expected = false;
  if (!log_running.compare_exchange_strong(expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    return;
  }

  log_thread = std::thread([]() {
    while (log_running.load(std::memory_order_acquire)) {
      log_update();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    log_update();
  });
}

// Stop the background thread, flush remaining logs, and close the optional file
// sink.
inline void log_shutdown() {
  if (!log_running.exchange(false, std::memory_order_acq_rel)) {
    log_clear_output_file();
    return;
  }

  if (log_thread.joinable()) {
    log_thread.join();
  }

  log_clear_output_file();
}

} // namespace LK

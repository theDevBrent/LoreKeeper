# LoreKeeper

LoreKeeper is a small single-header logging library aimed at game-engine-style
projects. It uses a fixed-size ring buffer and a background thread so gameplay
or engine code can enqueue log messages quickly while printing happens later.

It currently supports:

- header-only integration
- log levels like `LOG_INFO`, `LOG_WARN`, and `LOG_ERROR`
- multi-producer thread-safe enqueueing
- dropped-log accounting when the queue is full
- reserved queue space for higher-priority warning and error logs

## Installation

There is nothing to install as a package. Just copy `lore_keeper.h` into your
project and include it where you want to use the logger.

```cpp
#include "lore_keeper.h"
```

## Basic usage

Initialize the logger once during startup and shut it down when your program
exits.

```cpp
#include "lore_keeper.h"

int main() {
  LK::log_initialize();

  LK::LOG_INFO("Engine starting");
  LK::LOG_WARN("Low memory budget: %d MB left", 256);
  LK::LOG_ERROR("Failed to load asset: %s", "enemy.mesh");

  LK::log_shutdown();
  return 0;
}
```

Typical output looks like this:

```text
[2026-03-24 02:29:20.123] [INFO] Engine starting
[2026-03-24 02:29:20.124] [WARN] Low memory budget: 256 MB left
[2026-03-24 02:29:20.125] [ERROR] Failed to load asset: enemy.mesh
```

## Log levels

The available logging functions are:

- `LK::LOG_INFO(...)`
- `LK::LOG_WARN(...)`
- `LK::LOG_ERROR(...)`
- `LK::LOG_VERBOSE(...)`
- `LK::LOG_AI(...)`

These functions capture the calling file and line automatically, but LoreKeeper
hides that source location in output by default.

If you want file names and line numbers in emitted log lines, define
`LOG_FILE_NAME` before including the header:

```cpp
#define LOG_FILE_NAME
#include "lore_keeper.h"
```

With that enabled, output looks like:

```text
[2026-03-24 02:29:20.123] [INFO] main.cpp:6 | Engine starting
```

## Filtering logs

You can control which log levels are enabled by updating `LK::log_filter_mask`.

```cpp
LK::log_filter_mask.store(LK::LEVEL_WARN | LK::LEVEL_ERROR);
```

That example keeps warnings and errors enabled while filtering out the others.

## Writing logs to a file

LoreKeeper can mirror drained log output into an append-mode file. The file is
written by the same background consumer path that prints to standard output, so
producer threads do not take on extra file I/O work.

File output is opt-in. If `LK::log_set_output_file()` is never called, logs only go
to standard output.

```cpp
#include "lore_keeper.h"

int main() {
  if (!LK::log_set_output_file("engine.log")) {
    return 1;
  }

  LK::log_initialize();
  LK::LOG_INFO("File logging enabled");
  LK::LOG_ERROR("Something went wrong: %d", 42);
  LK::log_shutdown();
  return 0;
}
```

This keeps the existing console output and also appends the same lines to
`engine.log`. Call `LK::log_clear_output_file()` if you want to stop mirroring to a
file before shutdown.

## Reserved high-priority queue space

LoreKeeper reserves part of the ring buffer for `LOG_WARN` and `LOG_ERROR` so
lower-priority traffic does not crowd out more important messages too early.

Projects can override the reserved high-priority queue space by defining
`LOG_RESERVED_PRIORITY_SLOTS` before including `lore_keeper.h`, or by passing
it as a compiler define.

Example:

```cpp
#define LOG_RESERVED_PRIORITY_SLOTS 128
#include "lore_keeper.h"
```

## How it works

When you call a logging function, LoreKeeper formats the message and pushes it into
a fixed-size ring buffer instead of printing immediately. A background thread
started by `LK::log_initialize()` periodically drains that queue and writes the
messages to standard output.

This keeps logging lightweight for the calling thread and allows multiple
producer threads to enqueue logs safely at the same time. If the queue fills up,
LoreKeeper counts dropped messages and reports that loss during a later flush.

Warnings and errors get special treatment: part of the queue is reserved for
them so a flood of lower-priority messages does not consume the entire buffer
too early.

## Testing

Run the checked-in regression tests with:

```sh
make test
```

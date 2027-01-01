#pragma once

// Applies settings.json's `logging.*` to the process-wide logger.
//
// The log matters beyond diagnostics: much of this codebase's error handling
// IS the log (dropped command results, a dropped subagent result, a plugin
// found twice), and an auto-spawned server has no terminal, so without the
// file sink those go nowhere.
//
// Contract: call ONCE per process, early in main, before any other thread
// can call DefaultLogger() (a thread that never logs -- the server's startup
// deadline writes with write(2) -- may already run). DefaultLogger() resolves the default logger through a raw
// pointer on every call (see logger.hpp), so swapping it while another thread
// logs would free a logger under that thread. Lines logged before this call
// go to spdlog's built-in console logger. It is a free function main calls
// explicitly because the settings it reads live a layer above common/.

#include <cstdint>
#include <string>
#include "minimal/common/policy.hpp"

namespace minimal::common {

struct LoggingOptions {
    std::string level = "info";
    std::string path{};  // empty: console only
    std::int64_t max_size_mb = kDefaultLogMaxSizeMb;
    std::int64_t max_files = kDefaultLogMaxFiles;
    // The console sink is on by default (a server in a terminal keeps printing
    // there; the file is an addition, not a replacement). The client opts out:
    // it owns the terminal -- an out-of-band write desyncs the TUI's alternate
    // screen, and headless stdout carries JSONL -- so its logs are file-only.
    bool console = true;
    // The console sink writes to stderr instead of stdout: for a command
    // whose stdout is its output (`minimal status-bar`), so a warning is
    // seen without ending up in what is piped or pasted.
    bool console_stderr = false;
    // With console=false and no file that could be opened, the messages go
    // to stderr rather than nowhere -- unless this is false: the TUI's
    // alternate screen IS the terminal, and a stray line desyncs its
    // repaints. Such a caller reports the returned problem itself, before it
    // takes the screen, and logs nothing for the run.
    bool stderr_fallback = true;
};

// Returns a human-readable problem, or empty on success. Never throws and never
// fails hard: a log file that cannot be opened degrades to console-only, because
// refusing to start over logging would be a worse outcome than logging less.
std::string ConfigureLogging(const LoggingOptions& options);

}  // namespace minimal::common

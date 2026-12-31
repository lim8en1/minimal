#pragma once

// Startup's logged warnings, on the terminal before the TUI takes it.
//
// The TUI logs to a file only: its alternate screen IS the terminal, and a
// stray stderr line desyncs it. So a warning shared code logs while the TUI
// starts -- a theme section naming no loaded plugin, a plugin file found
// twice -- reached only the log, though the screen is not taken until the
// first frame. HoldStartupWarnings keeps every warn+ line from then on;
// ReleaseStartupWarnings, just before the screen is taken (or on a failed
// start, before the exit), prints them to stderr the way startup's own
// warnings are printed, and the hold ends. Headless modes never hold: they
// load no theme and no client plugin.

#include <cstddef>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <spdlog/sinks/base_sink.h>

namespace minimal::client {

// The sink behind the two calls below: holds warn+ lines until Release, then
// holds nothing. It stays on the logger afterwards (removing a sink while
// another thread logs is a race); released, it drops every line at once.
class StartupWarningSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    // Prints what it holds to `out`, one "minimal: warning: ..." (or
    // "error") line each and a count of the lines past the cap, and holds
    // nothing from then on. Idempotent.
    void Release(std::FILE* out);

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override;
    void flush_() override {}

private:
    bool released_ = false;
    std::vector<std::string> lines_;
    std::size_t dropped_ = 0;   // past kStartupWarningsHeld
};

// Adds the sink to the default logger. Call once, right after
// ConfigureLogging, while the process is still single-threaded (that
// header's contract).
void HoldStartupWarnings();
// Prints the held lines to stderr and ends the hold; a no-op without a hold,
// and after the first call.
void ReleaseStartupWarnings();

}  // namespace minimal::client

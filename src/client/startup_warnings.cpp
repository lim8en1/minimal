#include "minimal/client/startup_warnings.hpp"

#include <utility>

#include <spdlog/spdlog.h>

#include "minimal/client/ui_policy.hpp"

namespace minimal::client {
namespace {

// The process's hold, if HoldStartupWarnings made one.
std::shared_ptr<StartupWarningSink>& Held() {
    static std::shared_ptr<StartupWarningSink> sink;
    return sink;
}

}  // namespace

void StartupWarningSink::sink_it_(const spdlog::details::log_msg& msg) {
    if (released_ || msg.level < spdlog::level::warn) return;
    if (lines_.size() >= kStartupWarningsHeld) {
        ++dropped_;
        return;
    }
    std::string line =
        msg.level == spdlog::level::warn ? "minimal: warning: " : "minimal: error: ";
    line.append(msg.payload.data(), msg.payload.size());
    lines_.push_back(std::move(line));
}

void StartupWarningSink::Release(std::FILE* out) {
    std::vector<std::string> lines;
    std::size_t dropped = 0;
    {
        // base_sink's own lock: sink_it_ runs under it.
        std::lock_guard<std::mutex> lock(mutex_);
        if (released_) return;
        released_ = true;
        lines.swap(lines_);
        dropped = dropped_;
    }
    for (const auto& line : lines) std::fprintf(out, "%s\n", line.c_str());
    if (dropped > 0) {
        std::fprintf(out,
                     "minimal: %zu more startup warnings or errors not shown (the client log "
                     "has them)\n",
                     dropped);
    }
    std::fflush(out);
}

void HoldStartupWarnings() {
    if (Held()) return;
    Held() = std::make_shared<StartupWarningSink>();
    // The logger common::DefaultLogger() forwards to, as ConfigureLogging
    // just installed it.
    spdlog::default_logger_raw()->sinks().push_back(Held());
}

void ReleaseStartupWarnings() {
    if (Held()) Held()->Release(stderr);
}

}  // namespace minimal::client

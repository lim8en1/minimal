#pragma once

// The lines common::DefaultLogger() writes while a LogCapture is alive: for
// tests that pin what the OPERATOR reads (the server log) next to what the
// model reads (docs/PLUGINS.md "What a tool tells the model").
//
// Never swaps spdlog's default logger: common::Logger reads it through an
// unlocked raw pointer on every thread (interpreter readers, MCP workers),
// so a swap while one of them logs is a race on a logger being destroyed.
// Instead the test main gives the default logger one extra sink, once,
// before anything runs (InstallLogCaptureHub): a dist_sink_mt, which adds and
// removes its own sinks under its own mutex. A capture is one of those.

#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/dist_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace minimal::testing {

class CapturingSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> Lines() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines_.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}

private:
    std::vector<std::string> lines_;
};

// The fan-out every LogCapture hangs off, for the life of the process.
inline const std::shared_ptr<spdlog::sinks::dist_sink_mt>& LogCaptureHub() {
    static const auto hub = std::make_shared<spdlog::sinks::dist_sink_mt>();
    return hub;
}

// Once, from the test main, while the process is still single-threaded: the
// default logger is rebuilt with the hub as one more sink (same name, level
// and flush level, the same sinks first).
inline void InstallLogCaptureHub() {
    const std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
    std::vector<spdlog::sink_ptr> sinks = previous->sinks();
    sinks.push_back(LogCaptureHub());
    auto logger = std::make_shared<spdlog::logger>(previous->name(), sinks.begin(), sinks.end());
    logger->set_level(previous->level());
    logger->flush_on(previous->flush_level());
    spdlog::set_default_logger(std::move(logger));
}

// Captures info and up (the default logger's level) while alive.
struct LogCapture {
    std::shared_ptr<CapturingSink> sink = std::make_shared<CapturingSink>();

    LogCapture() {
        // A test that replaced the default logger and did not restore it
        // would leave every capture silently empty: say so instead.
        const std::shared_ptr<spdlog::logger> logger = spdlog::default_logger();
        const auto& sinks = logger->sinks();
        if (std::find(sinks.begin(), sinks.end(), LogCaptureHub()) == sinks.end()) {
            throw std::logic_error(
                "LogCapture: the default logger has no capture hub (InstallLogCaptureHub runs "
                "in the test main; a test that replaces the default logger must restore it)");
        }
        LogCaptureHub()->add_sink(sink);
    }
    ~LogCapture() { LogCaptureHub()->remove_sink(sink); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    // Lines containing `fragment`.
    std::size_t Count(const std::string& fragment) {
        std::size_t count = 0;
        for (const auto& line : sink->Lines()) count += line.find(fragment) != std::string::npos;
        return count;
    }
};

}  // namespace minimal::testing

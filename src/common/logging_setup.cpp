#include "minimal/common/logging_setup.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/policy.hpp"

#include <spdlog/spdlog.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <vector>

namespace minimal::common {
namespace {

spdlog::level::level_enum ParseLevel(const std::string& name, std::string& error) {
    if (name == "trace") return spdlog::level::trace;
    if (name == "debug") return spdlog::level::debug;
    if (name == "info") return spdlog::level::info;
    if (name == "warn") return spdlog::level::warn;
    if (name == "error") return spdlog::level::err;
    if (name == "critical") return spdlog::level::critical;
    if (name == "off") return spdlog::level::off;
    // Reported rather than silently defaulted: a misspelled level is exactly the
    // kind of thing that looks configured and does nothing.
    error = "unknown logging.level '" + name + "'; using info";
    return spdlog::level::info;
}

}  // namespace

std::string ConfigureLogging(const LoggingOptions& options) {
    // Accumulated, not overwritten: level and path are independent knobs, and
    // a bad path must not hide a misspelled level.
    std::vector<std::string> problems;
    std::string level_error;
    const auto level = ParseLevel(options.level, level_error);
    if (!level_error.empty()) problems.push_back(std::move(level_error));

    std::vector<spdlog::sink_ptr> sinks;
    // The console sink stays by default: a server started in a terminal should
    // keep printing there; the file is an addition, not a replacement. The
    // client opts out (see LoggingOptions::console).
    if (options.console && options.console_stderr) {
        sinks.push_back(std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
    } else if (options.console) {
        sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
    }

    if (!options.path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(options.path).parent_path(), ec);
        try {
            // spdlog's own rotation, per ARCHITECTURE.md: "no custom rotation
            // code". Sizes are clamped to something sane rather than trusted --
            // max_size_mb: 0 would make every message rotate. The high side
            // too: settings.json bounds it, but a direct caller's huge value
            // wrapped in the multiply -- to 0, which spdlog refuses (reported
            // as a bogus "cannot open logging.path"), or to a tiny size.
            constexpr auto kMaxSizeMb =
                static_cast<std::int64_t>(std::numeric_limits<std::size_t>::max() / common::kMiB);
            const std::int64_t size_mb =
                options.max_size_mb > 0 ? std::min(options.max_size_mb, kMaxSizeMb)
                                        : kDefaultLogMaxSizeMb;
            const std::size_t max_bytes = static_cast<std::size_t>(size_mb) * common::kMiB;
            const std::size_t max_files = static_cast<std::size_t>(
                options.max_files > 0 ? std::min(options.max_files, kMaxLogMaxFiles)
                                      : kDefaultLogMaxFiles);
            sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                options.path, max_bytes, max_files));
        } catch (const std::exception& e) {
            // A log file we cannot open must not stop the server: this
            // degrades rather than fails. STDERR, not stdout, for the
            // fallback: a console=false caller opted out because it owns
            // stdout for something else (headless JSONL, the TUI's alternate
            // screen), and writing there would corrupt that stream rather
            // than merely duplicate console output.
            if (sinks.empty() && options.stderr_fallback) {
                sinks.push_back(std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
            }
            problems.push_back("cannot open logging.path '" + options.path + "': " + e.what());
        }
    }

    // A logger with zero sinks silently discards every message -- total log
    // loss with no diagnostic anywhere. Reachable with console=false and an
    // empty (the default) path, which nothing rejected before this.
    if (sinks.empty() && !options.stderr_fallback) {
        // Chosen by the caller (see LoggingOptions::stderr_fallback), who
        // says the returned problem: every line is discarded, and that is
        // always reported -- an unopenable file recorded its own reason
        // above; with no file configured at all, this is the reason.
        sinks.push_back(std::make_shared<spdlog::sinks::null_sink_mt>());
        if (options.path.empty()) {
            problems.push_back("no log sink configured (console disabled and logging.path "
                               "empty); logging nothing");
        }
    } else if (sinks.empty()) {
        sinks.push_back(std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
        problems.push_back("no log sink configured (console disabled and logging.path empty); "
                           "falling back to stderr");
    }

    auto logger = std::make_shared<spdlog::logger>("minimal", sinks.begin(), sinks.end());
    logger->set_level(level);
    // Every info+ line is flushed as written: the file sink is stdio-buffered,
    // and with flush_on(warn) a quiet server's info lines (a schedule firing,
    // a session ending) reached the file only at exit, while the console
    // showed them live. The log is low-volume at info, so a flush per line is
    // cheap; debug/trace lines ride along with the next info+ flush rather
    // than paying one each when the level is turned down for a hunt.
    logger->flush_on(spdlog::level::info);
    // spdlog reports its own failures (a full disk, a failed rotation) on
    // stderr; a caller that keeps every line off stderr owns that stream
    // (the TUI's screen), so those go nowhere too.
    if (!options.console && !options.stderr_fallback) {
        logger->set_error_handler([](const std::string&) {});
    }
    spdlog::set_default_logger(std::move(logger));

    std::string error;
    for (const auto& problem : problems) {
        if (!error.empty()) error += "; ";
        error += problem;
    }
    return error;
}

}  // namespace minimal::common

#include "minimal/client/ui_config.hpp"

#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <system_error>

#include <nlohmann/json.hpp>

#include "minimal/client/config_file_io.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/client/session_state_policy.hpp"
#include "minimal/client/ui_policy.hpp"

namespace minimal::client {

UiConfig LoadUiConfig(const std::filesystem::path& config_dir) {
    UiConfig config;
    const auto path = config_dir / "ui.json";
    // The shared bounded reader: a FIFO named ui.json blocked startup, an
    // oversized one was read whole, and an I/O error mid-read looked like
    // end of file -- reported as malformed, or read as a cut-off document.
    auto read = common::ReadFile(path);
    if (read.status == common::ReadFileResult::Status::kNotFound) {
        return config;  // fresh config dir: defaults
    }
    // Logged: this runs under the startup hold (startup_warnings.hpp), which
    // puts the log's warnings on the terminal before the TUI takes it -- a
    // broken ui.json never starts silently on defaults. Printed here as
    // well, each showed twice.
    const auto say = [](const std::string& message) { common::DefaultLogger().warn("{}", message); };
    if (!read.ok()) {
        say("ui.json cannot be read (" + read.error + ") -- using defaults");
        return config;
    }
    const std::string contents = std::move(read.contents);
    // An empty (or blank) file is no settings, as a missing one (the save
    // path writes it the same way): defaults, nothing to warn about.
    if (contents.find_first_not_of(" \t\r\n") == std::string::npos) return config;

    const auto parsed = nlohmann::json::parse(contents, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        say("ui.json is malformed (not a JSON object) -- using default UI settings");
        return config;
    }
    // The UI file degrades instead of refusing: each bad field is warned and
    // keeps its default, through the same strict reader every config uses --
    // so an unknown or misspelled key is named rather than silently ignored.
    // The reader's unknown-key warning already says it is ignored.
    // Logged like `say`: on the terminal through the startup hold, and in
    // client.log too (stderr alone left the log without them).
    const auto warn = [](const std::string& message) {
        const bool said = message.size() >= 7 && message.compare(message.size() - 7, 7, "ignored") == 0;
        common::DefaultLogger().warn("{}{}", message, said ? "" : " -- ignored");
    };
    config::Reader reader(parsed, "ui.json", "", warn);
    const auto lenient = [&warn](const std::function<void()>& read) {
        try {
            read();
        } catch (const config::ConfigError& error) {
            warn(error.what());
        }
    };
    // Lenient too: a status_segments that is not an object is warned about
    // and ignored like any bad entry in it, never an escape that ends the
    // TUI (or `minimal status-bar`) over a cosmetic file.
    std::vector<std::pair<std::string, const nlohmann::json*>> segments;
    lenient([&] { segments = reader.Entries("status_segments"); });
    for (const auto& [id, value] : segments) {
        lenient([&] {
            if (value->is_boolean()) {
                if (value->get<bool>()) {
                    reader.Fail("status_segments." + id,
                                "true means nothing here: a segment shows where its plugin "
                                "places it; false hides it, {\"side\", \"order\"} moves it");
                }
                config.status_segments[id] = StatusSegmentOverride{.hidden = true};
                return;
            }
            if (!value->is_object()) {
                reader.Fail("status_segments." + id,
                            "must be false or {\"side\": \"left\"|\"right\", \"order\": int}");
            }
            config::Reader entry = reader.Child(*value, "status_segments." + id);
            StatusSegmentOverride override;
            if (const auto side = entry.MaybeEnum("side", {"left", "right"})) {
                override.side = *side == "left" ? plugins::StatusPlacement::Side::kLeft
                                                : plugins::StatusPlacement::Side::kRight;
            }
            if (const auto order = entry.MaybeInt("order", std::numeric_limits<int>::min(),
                                                  std::numeric_limits<int>::max())) {
                override.order = static_cast<int>(*order);
            }
            entry.Finish(config::UnknownKeys::kWarn);
            config.status_segments[id] = override;
        });
    }
    lenient([&] { config.theme = reader.String("theme", config.theme); });
    const auto bounded_int = [&](const char* key, int& out, int floor) {
        lenient([&] {
            out = static_cast<int>(reader.Int(key, out, floor, std::numeric_limits<int>::max()));
        });
    };
    bounded_int("scrollback_window_max_messages", config.scrollback_window_max_messages, 1);
    // Floored (kMinToolOutputBufferBytes): below the head+marker+tail split's
    // fixed overhead, head_bytes/tail_budget underflowed to a huge size_t and
    // threw std::out_of_range out of the gRPC reader thread on the first delta
    // past the cap.
    bounded_int("tool_output_buffer_bytes", config.tool_output_buffer_bytes,
                kMinToolOutputBufferBytes);
    bounded_int("panel_height", config.panel_height, kMinPanelRows);
    // Each field on its own: a bad width keeps the default and `shown` still
    // applies.
    std::optional<config::Reader> side;
    lenient([&] { side = reader.MaybeObject("side_panel"); });
    if (side.has_value()) {
        lenient([&] {
            config.side_panel.width = static_cast<int>(side->Int(
                "width", config.side_panel.width, kMinSidePanelColumns, kMaxSidePanelColumns));
        });
        lenient([&] { config.side_panel.shown = side->Bool("shown", config.side_panel.shown); });
        side->Finish(config::UnknownKeys::kWarn);
    }

    reader.Finish(config::UnknownKeys::kWarn);
    return config;
}

namespace {

// The ONE managed write's shared core: loads ui.json (if present and
// parseable), hands the parsed document to `mutate`, and writes it back
// atomically. Every key the mutator does not touch survives verbatim -- the
// file is the user's, and rewriting it from a default struct would silently
// drop status_segments and the bounded-int knobs.
//
// Refuses to run on a file we cannot READ (permission, transient I/O) or
// cannot PARSE: bytes we cannot understand are the user's, and silently
// replacing them would destroy their config. Returns false (warned) instead
// -- the caller's in-session change has already applied; only the restart
// persistence is skipped.
bool UpdateUiJson(const std::filesystem::path& config_dir, const char* what,
                  const std::function<void(nlohmann::json&)>& mutate) {
    const auto path = config_dir / "ui.json";
    nlohmann::json doc = nlohmann::json::object();
    std::string existing;
    {
        // Not exists(): a stat error read as "no file", and the write below
        // replaced the user's real (merely unreadable) file.
        auto read = common::ReadFile(path);
        if (read.ok()) {
            existing = std::move(read.contents);
        } else if (read.status != common::ReadFileResult::Status::kNotFound) {
            // Exists but could not be read: never treat that as "empty" --
            // the write below would otherwise replace the user's real
            // (merely unreadable) file with a fresh, near-empty document.
            // The reason, not a guess: too large or an I/O error is not
            // fixed by permissions.
            common::DefaultLogger().warn("{} -- {} NOT persisted", read.error, what);
            return false;
        }
    }
    // An empty (or blank) file holds nothing to lose: written like a
    // missing one.
    if (existing.find_first_not_of(" \t\r\n") != std::string::npos) {
        auto parsed = nlohmann::json::parse(existing, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            // Same discipline as client-plugins.json's malformed handling.
            common::DefaultLogger().warn(
                "ui.json is malformed -- {} NOT persisted; fix or remove "
                "the file to enable persistence", what);
            return false;
        }
        doc = std::move(parsed);
    }
    mutate(doc);

    // Atomic write: serialize to a sibling tmp file, then rename over the
    // original. A crash mid-write leaves ui.json.tmp behind (harmless) rather
    // than a truncated ui.json (which LoadUiConfig would degrade to defaults,
    // dropping the user's other keys).
    // The non-throwing overloads: this is best-effort (ui_config.hpp), and
    // an unwritable or file-blocked config dir otherwise threw out of the
    // /theme handler inside the running TUI. dump replaces invalid UTF-8
    // (a theme name is the user's bytes) rather than throwing type_error.
    std::error_code ec;
    std::filesystem::create_directories(config_dir, ec);
    if (ec) {
        common::DefaultLogger().warn("could not create {} -- {} not persisted: {}",
                                     config_dir.string(), what, ec.message());
        return false;
    }
    const std::string serialized =
        doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (!WriteConfigFileAtomic(path, serialized)) {
        common::DefaultLogger().warn("could not write {} -- {} not persisted",
                                     path.string(), what);
        return false;
    }
    return true;
}

}  // namespace

bool SaveThemePreference(const std::filesystem::path& config_dir, const std::string& name) {
    return UpdateUiJson(config_dir, "theme preference", [&](nlohmann::json& doc) {
        doc["theme"] = name;
    });
}

}  // namespace minimal::client

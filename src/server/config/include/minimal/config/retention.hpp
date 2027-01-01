#pragma once

// Session retention classes (settings.json sessions.retention_classes and
// sessions.retention_defaults). A session row stores a class NAME; the
// duration lives here only, looked up when the sweeper runs, so editing a
// class re-tunes every session in it. Everything outside config -- presets,
// --retention, the picker, /retention -- names classes, never durations.

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace minimal::config {

// Built in, forever, and not redefinable: the class every pre-retention
// session and every interactive session (by default) is in.
inline constexpr std::string_view kRetentionKeep = "keep";

// "0" (purge when the session ends) or a whole number with a unit: m, h, d
// or w -- "90m", "12h", "30d", "2w". Seconds, or nullopt when malformed.
std::optional<std::int64_t> ParseRetentionDuration(std::string_view text);

// The compact form ParseRetentionDuration reads back: the largest of d, h, m
// that divides evenly ("30d", "90m"), "0" for zero.
std::string FormatRetentionDuration(std::int64_t seconds);

// A class name: [a-z0-9][a-z0-9._-]*, the same slug shape as a group name.
bool IsRetentionClassName(std::string_view name);

struct RetentionSettings {
    // Name -> seconds; `keep` is never here (it has no duration). Transparent:
    // Defines/Seconds run per session in listings and the sweeper.
    std::map<std::string, std::int64_t, std::less<>> classes;
    // Which class a new session gets when neither a flag, its preset nor its
    // group named one, by how it started.
    std::string interactive_default = std::string(kRetentionKeep);
    std::string headless_default = "default";
    std::string launched_default = "runs";

    RetentionSettings();

    // keep, or a configured class.
    bool Defines(std::string_view name) const;
    // The class's duration; nullopt for keep and for an unknown name (both
    // mean "never expires": an unknown class keeps the session).
    std::optional<std::int64_t> Seconds(std::string_view name) const;
    // "keep, default (30d), runs (7d), scratch (0)" -- for an error that
    // names an unknown class.
    std::string Describe() const;
};

}  // namespace minimal::config

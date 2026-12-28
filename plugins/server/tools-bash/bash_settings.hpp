#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>
#include "minimal/common/units.hpp"
#include "minimal/sidecar/policy.hpp"
#include "policy.hpp"

namespace minimal::tools_bash {

// This plugin's own config, the "config" object on its plugins.json entry.
// Core keeps it as raw JSON precisely so each plugin owns its own schema --
// this is that schema, and nothing outside tools-bash needs to know it.
struct BashSettings {
    // No timeouts here: how long a command holds the turn before it moves to
    // the background, and the most it may run, are core's (settings.json
    // tools.auto_detach_s and tools.max_runtime_s), handed to every call on
    // ToolContext -- one rule for every tool that runs processes.
    //
    // Per-session cap on LIVE background tasks. Over the limit is an error
    // result the model adapts to, not a queue -- the same ruling as the
    // subagents plugin's max_concurrent.
    int max_background_tasks = kDefaultMaxBackgroundTasks;
    // Bounds the PERSISTED result (the ToolResultBlock the model sees). Live
    // streaming through emit_output is uncapped -- that channel is lossy by
    // design, this one is the record.
    std::int64_t max_output_bytes = kDefaultMaxOutputBytes;
    // RLIMIT_FSIZE backstop, reachable now that redirection works (`cmd > big`).
    std::int64_t max_file_size_bytes = sidecar::kFileSizeBackstopBytes;
    // MemoryMax of the transient systemd scope each command runs in, percent
    // of physical RAM; 0 = no scope. Linux with a reachable user manager only
    // (see memory_scope.hpp); elsewhere commands run unscoped regardless.
    int memory_max_percent = kDefaultMemoryMaxPercent;
    // Operator-swappable, like everything else here: a different POSIX shell, or
    // a wrapper that enters a container, needs no code change.
    std::string shell = "/bin/sh";
    // "allowlist" (default): the session's shell environment seeds from a
    // filtered set ($HOME, $PATH, $TMPDIR, ... -- see bash_session_state.cpp).
    // The server process's environment carries provider API keys; seeding ALL
    // of it let a model-authored `env` persist credentials into the
    // transcript. "all" restores the full seed as an explicit operator choice.
    std::string inherit_env = "allowlist";
};

// Every field optional; a missing field keeps the struct's default. A present
// field of the wrong type or out of range, or an unknown field, throws
// config::ConfigError naming it -- the plugin then fails to load, loudly.
BashSettings ParseBashSettings(const nlohmann::json& config);

}  // namespace minimal::tools_bash

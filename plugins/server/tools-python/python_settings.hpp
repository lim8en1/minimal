#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/common/units.hpp"
#include "minimal/sidecar/policy.hpp"
#include "policy.hpp"
#include "minimal/common/clock.hpp"

namespace minimal::tools_python {

// Ceiling for every seconds value that feeds `now() + std::chrono::seconds(N)`
// (a request's kill deadline, the startup and install bounds): converting to a
// nanosecond-resolution duration overflows a 64-bit rep above ~9.2e9 seconds
// (~292 years) and wraps to a deadline in the PAST -- a request would be
// SIGINT'd and hard-killed at once despite asking for more time. The longest
// deadline the clock can represent (common::kMaxDeadline).
inline constexpr std::int64_t kMaxSaneRuntimeSeconds =
    common::MillisToSeconds(common::kMaxDeadline.count());

// This plugin's config, the object in plugins.d/tools-python.json. Core
// keeps it raw precisely so each plugin owns its schema -- this is that schema.
// ALL times are SECONDS (this plugin's schema contract; interpreter interaction
// is second-scale). How long a call holds the turn, and the most it may run,
// are core's (settings.json tools.auto_detach_s / tools.max_runtime_s), not
// this file's.
struct PythonSettings {
    // Fallback interpreter (used for the bare-python path and for venv
    // creation). Resolved on PATH at use time.
    std::string python = "python3";
    // Bounded spawn+handshake window for a new interpreter (a broken venv is
    // caught here, not mid-use).
    std::int64_t startup_timeout = kDefaultStartupTimeoutSeconds;
    // Bounded venv creation / package installation.
    std::int64_t install_timeout = kDefaultInstallTimeoutSeconds;
    // How long python_interrupt waits for evidence the SIGINT landed before
    // reporting "no reaction", and an expired kill deadline before the hard
    // kill.
    std::int64_t grace_seconds = kDefaultGraceSeconds;
    // Bounds the PERSISTED result text per request (the transcript's copy).
    std::int64_t max_output_bytes = kDefaultMaxOutputBytes;
    // Driver-side per-stream capture cap (stdout/stderr inside the
    // interpreter), communicated via _MINIMAL_PY_CAPTURE at spawn. Bounds the
    // protocol line size; max_output_bytes bounds what is persisted.
    std::int64_t max_capture_bytes = kDefaultMaxCaptureBytes;
    // RLIMIT_CPU backstop for the interpreter process, seconds. 0 = disabled:
    // the interpreter's clock is the session's clock, and a CPU-spinning live
    // session is the model's/user's to interrupt -- the default stance is
    // "timeouts demote, never destroy".
    std::int64_t rlimit_cpu_seconds = 0;
    // RLIMIT_FSIZE backstop for files the executed code writes.
    std::int64_t max_file_size_bytes = sidecar::kFileSizeBackstopBytes;
    // MemoryMax of the transient systemd scope the interpreter runs in,
    // percent of physical RAM; 0 = no scope. Linux with a reachable user
    // manager only (sidecar/memory_scope.hpp). Read at spawn: a change
    // reaches the next interpreter, not a running one.
    int memory_max_percent = kDefaultMemoryMaxPercent;
    // The live-output ring for python_output polling (head+tail windows over
    // the running request's stdout stream; see stream_ring.hpp). The ring
    // exists only while a request is running and is discarded on completion.
    std::int64_t stream_head_bytes = kDefaultStreamHeadBytes;
    std::int64_t stream_tail_bytes = kDefaultStreamTailBytes;
    // No wait or kill timers here: how long python_exec waits before its
    // code continues in the background, and the most a request may run, are
    // core's (settings.json tools.auto_detach_s and tools.max_runtime_s),
    // handed to every call on ToolContext -- one rule for every tool that
    // runs processes.
};

// Every field optional; a missing field keeps the struct's default. A present
// field of the wrong type or out of range, or an unknown field, throws
// config::ConfigError naming it -- the plugin then fails to load, loudly.
PythonSettings ParsePythonSettings(const nlohmann::json& config);

// The preset's options for this plugin (its `plugins: {tools-python:
// {options: ...}}`) -- the per-preset DECLARED package contract. Merged
// per-key over the plugin config would conflate two different things: the
// options carry the DECLARED SET (packages/requirements) and the plugin
// config carries operator knobs (timeouts, binaries). They do not share keys,
// so there is nothing to merge -- the options are bound once per preset
// (MakeSliceBinder) and read per invocation from ToolContext::preset_state,
// the knobs are parsed once at registration.
struct PythonSlice {
    // pip requirement specs, verbatim ("impacket", "pefile==2023.2.7", or a
    // URL, a path, `name @ url`); none starts with '-'.
    std::vector<std::string> packages;
    // Requirements files, project_root-relative paths.
    std::vector<std::string> requirements;

    bool empty() const { return packages.empty() && requirements.empty(); }
};

// Null-safe: a preset that gives no options yields an empty contract.
// Throws config::ConfigError naming the key for malformed options.
PythonSlice ParseSlice(const nlohmann::json* options);

// The plugin's state binder (agent::PresetStateBinder): a preset's slice,
// parsed once when it resolves -- malformed options fail that preset instead
// of every python_exec call. The state is a PythonSlice; none (null) for a
// preset that gives no options.
agent::PresetStateBinder MakeSliceBinder();

}  // namespace minimal::tools_python

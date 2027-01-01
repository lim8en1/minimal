#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "minimal/tools/permission.hpp"
#include <vector>

#include <nlohmann/json.hpp>
#include "minimal/config/context_contributor_settings.hpp"
#include "minimal/config/project_local_mode.hpp"
#include "minimal/config/retention.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/config/advisor_policy.hpp"
#include "minimal/config/policy.hpp"

namespace minimal::config {

// When automatic context compaction fires. Exactly one strategy; the loader
// rejects anything else. Absent means "never trigger".
// - FixedTokens:      trigger when context occupancy crosses `tokens`.
// - PercentOfWindow:  trigger when occupancy crosses `percent`% of the active
//                     provider entry's context_window_tokens.
// - WindowBuffer:     trigger when occupancy comes within `buffer_tokens` of
//                     the window (trigger = window - buffer).
// The window-relative strategies need a window to be relative to: a provider
// entry without context_window_tokens means the trigger never fires (the
// agent loop resolves this and says so; see agent/compaction_trigger).
struct CompactionTriggerSettings {
    enum class Kind { Never, FixedTokens, PercentOfWindow, WindowBuffer };
    Kind kind = Kind::Never;
    std::int64_t tokens = 0;         // valid iff kind == FixedTokens
    int percent = 0;                 // valid iff kind == PercentOfWindow, 1..100
    std::int64_t buffer_tokens = 0;  // valid iff kind == WindowBuffer
};

// settings.json `compaction`: when and how a session's working history is
// compacted.
struct CompactionSettings {
    bool auto_compact = true;
    CompactionTriggerSettings context_compaction_trigger;
    // Absolute keep-recent budget; 0 = unset, compaction_replace_percent governs.
    std::int64_t compaction_keep_recent_tokens = 0;
    // Share of the working history (by estimated tokens, oldest first) that a
    // compaction REPLACES with the summary; the rest stays verbatim after it.
    // The summarizer itself always reads the whole history. 1..100; 100
    // replaces everything but the newest message (always kept whole, and the
    // cut never splits a tool call from its result). Ignored when
    // compaction_keep_recent_tokens is set (an absolute budget wins).
    int compaction_replace_percent = kDefaultCompactionReplacePercent;
    // S4: selects a CompactionStrategyRegistry entry by name. "summarize"
    // (free-text summary head) is core's own built-in and the default, so
    // this never resolves to nothing; plugins add others ("structured", the
    // compaction-structured plugin; the seeded settings.json selects it). A
    // name naming no registered strategy is a startup sanity-check warning,
    // not a crash -- the session falls back to the built-in. An agent
    // preset's `compaction_strategy:` frontmatter overrides this per agent.
    std::string compaction_strategy = "summarize";
    // An alternate <provider>/<model> for SUMMARIZATION calls (compaction)
    // only, never a session's own turns. Empty = compact on the session's
    // own model. Shape-checked by the sanity check; a reference
    // providers.json cannot resolve warns and behaves as empty.
    std::string compaction_model;
};

// settings.json `tokens`: how a session counts its context between the
// backend's reports.
struct TokensSettings {
    // The token counter (llm::TokenCounterRegistry name) for every model whose
    // providers.json entry names none. "estimate" is the tokens-estimate
    // plugin's bytes-per-token guess; "" counts nothing, and a session then
    // knows its context only from what the backend reports.
    std::string counter = "estimate";
};

// settings.json `tools`: core's own limits on every tool call, whoever
// provides the tool. A plugin's tool settings are not here: each plugin
// reads its own plugins.d/<name>.json.
struct ToolsSettings {
    // How many tool calls from one assistant turn may execute concurrently
    // (parallel dispatch -- see ARCHITECTURE.md "Tool dispatch"). 1 reproduces
    // the sequential behavior exactly. This is a WIDTH, not a thread-pool size:
    // the per-session pool is built from it, so 1 allocates no extra threads.
    int max_parallel_tool_calls = kDefaultMaxParallelToolCalls;
    // THE global ceiling on one tool call's serialized input. Every other
    // model-authored allocation has a bound; the input itself -- copied into
    // lifecycle events, permission requests and hook payloads -- was bounded
    // only by the model's output budget. Over the cap is an error result the
    // model adapts to, like every other refusal. 0 disables.
    std::int64_t max_input_bytes = kDefaultMaxToolInputBytes;
    // THE global ceiling on one tool call's RESULT, checked once after
    // execution regardless of which tool produced it. A core tool like bash
    // caps its own output (tools-bash's max_output_bytes), but that cap is the
    // plugin's own choice, not a harness guarantee -- an MCP tool or a
    // third-party plugin tool has no ceiling at all short of this one, so an
    // oversized response would otherwise ride straight into the model
    // request, into SQLite, and into every later turn's prefix until
    // compaction. Truncated over the cap, with a visible marker, never an
    // error result -- a large result is not a refusal. 0 disables.
    std::int64_t max_result_bytes = kDefaultMaxToolResultBytes;
    // One result's share of the model's context window, in percent; the
    // effective cap is the smaller of this and max_result_bytes. 0 disables
    // the window term.
    std::int64_t max_result_window_percent = kDefaultMaxToolResultWindowPercent;
    // Ceiling on one result's client-only display payload (serialized JSON).
    // Over it the payload is DROPPED, never truncated -- a cut diff misleads --
    // and the client falls back to the text. 0 disables.
    std::int64_t max_display_bytes = kDefaultMaxToolDisplayBytes;
    // After this long in the foreground, a call that can move its work to
    // the background (Tool::backgroundable) does, as the operator's alt+b
    // would: the result says it is still running as a task. 0 = never.
    std::chrono::seconds auto_detach = kDefaultToolAutoDetach;
    // The most one call's work may run, foreground and background together;
    // the tool kills it at this. The model's own `timeout` may only be
    // shorter. 0 = no cap.
    std::chrono::seconds max_runtime = kDefaultToolMaxRuntime;
};

struct ToolsViewSettings {
    std::int64_t stdout_buffer_lines = kDefaultToolsViewStdoutBufferLines;
};


struct ProjectLocalSettings {
    ProjectLocalMode mode = ProjectLocalMode::kTrusted;
};

struct LoggingSettings {
    std::string level = "info";
    std::string path;
    std::int64_t max_size_mb = common::kDefaultLogMaxSizeMb;
    std::int64_t max_files = common::kDefaultLogMaxFiles;
};

// Session lifetime policy (S5). Every timeout is a settings.json key with a
// documented default -- none of these is hardcoded at the use site -- and
// 0 means "never" wherever a 0 makes sense, so an operator can opt into the
// extreme policy rather than discover it is the only one.
struct SessionSettings {
    // How long a fully QUiescent detached session (no turn in flight, no live
    // background tasks, no subagent children, no subscribers) lives before the
    // reaper terminates it. Collecting a quiescent session is lossless: the
    // transcript stays in SQLite and re-attach becomes resume. 0 = never reap
    // (sessions live until explicitly terminated or deleted).
    std::int64_t detached_idle_ttl_seconds = kDefaultDetachedIdleTtl.count();
    // An unanswered permission/confirmation prompt is denied after this long.
    // 0 (the default) waits forever: a human may simply be away, and
    // auto-denying their work is worse than waiting (ARCHITECTURE.md).
    std::int64_t unattended_prompt_timeout_seconds = 0;
    // The never-attached guard: a session no client attaches to is terminated
    // after this grace period. Purely a safety net against a non-conforming
    // client; surfacing it here replaced a hardcoded constructor default.
    std::int64_t initial_attach_guard_seconds = kDefaultInitialAttachGuard.count();
    // Messages per page when a client pages through a stored transcript or
    // the session list (GetMessages, ListSessions). 0 = the server's default.
    std::int64_t scrollback_page_size = 0;
    // retention_classes + retention_defaults (retention.hpp).
    RetentionSettings retention;
};

// Server process lifetime. With detach, the server legitimately outlives its
// clients while sessions are still live; this governs the tail.
struct ServerSettings {
    // Once no client is attached, no session is live and no task is
    // pending, exit after this grace (ms). 0 = never exit (a daemon
    // deployment).
    std::int64_t idle_grace_ms = kDefaultIdleGrace.count();
    // Let an interactive client's start refresh the stale model lists of
    // providers.json "discover": true entries in the background
    // (ListModels.refresh_discovery_in_background), so the /model picker
    // catches up with the backends without a manual ctrl+r. The server never
    // fetches on its own at startup -- it serves the persisted lists -- and a
    // headless client never asks. false: lists change only on ctrl+r.
    bool discovery_warmup = true;
};

// `permissions`: the run mode sessions start in and the permission advisor.
// The rules themselves are the plugins' (permission_spec.hpp): their
// defaults, plugins.d/<plugin>.json "permissions", and presets' entries.
struct PermissionSettings {
    tools::PermissionRunMode default_run_mode = tools::PermissionRunMode::Normal;
    // The plugin name whose registered permission advisor answers Ask-gated
    // tool calls automatically (abstaining to the human). The startup sanity
    // check resolves it against loaded plugins and warns when it names
    // nothing. Unset means no advisor: every Ask reaches the human.
    std::optional<std::string> advisor;
    // Subagents default to NO advisor: an auto-approver silently governing
    // children the user never sees run is not a choice to make for them.
    // Opting in copies the parent's advisor to the child at spawn.
    bool advisor_inherit = false;
    // The budget an advisor gets to answer one Ask before the composition
    // abandons it and falls through to the human. An external decider (an LLM
    // judge, a remote policy service) can hang; without a budget a wedged
    // advisor wedges the session worker -- and through it Terminate, the
    // reaper and process shutdown. 0 disables the budget (Advise is then
    // bounded only by its cancellation contract).
    int advisor_timeout_ms = static_cast<int>(kDefaultAdvisorTimeout.count());
};

// `provider_retry`: how the agent loop retries a provider request that failed
// retryably (transport, 408, 429, 5xx). A Retry-After from the provider
// outranks the computed backoff.
struct ProviderRetrySettings {
    int max_retries = kDefaultProviderMaxRetries;
    std::int64_t base_delay_ms = kDefaultProviderRetryBaseDelay.count();
    std::int64_t max_delay_ms = kDefaultProviderRetryMaxDelay.count();
};

struct SettingsConfig {
    std::string default_agent_preset;
    // "<provider>/<model>". Was default_provider, which named a connection back
    // when a connection implied exactly one model.
    std::string default_model;
    // "<provider>/<model>" entries, in order: what a turn falls back to when
    // its model is unavailable (the agent loop's fallback). Independent of
    // default_model -- it covers whatever the turn runs on, a /model pick
    // included. A preset's `fallback_models:` replaces it. Shapes checked
    // here; resolution by the startup sanity check (warned, not refused).
    std::vector<std::string> fallback_models;
    // When an out-of-band message (a background task's result, a non-blocking
    // subagent's completion) lands on an IDLE session, run a turn for it
    // immediately instead of waiting for the next user turn. On by default:
    // the tools tell the model its detached work reports back on its own, and
    // without a wake that report waits for a user message nobody knows to
    // send. A wake is a real provider call, so an operator can turn it off.
    // Per-session, resolved at creation; never changes mid-life.
    bool background_wake = true;
    // Whether a user turn submitted while the session is PAUSED auto-resumes
    // it. On by default: the message IS the intent to continue. Per-session,
    // resolved at creation like background_wake.
    // (Top-level `pause_auto_resume_on_submit`, not under `sessions`.)
    bool pause_auto_resume_on_submit = true;
    CompactionSettings compaction;
    TokensSettings tokens;
    ToolsSettings tools;
    ToolsViewSettings tools_view;
    ProjectLocalSettings project_local;
    ContextContributorSettings context_contributors;
    SessionSettings sessions;
    ServerSettings server;
    PermissionSettings permissions;
    ProviderRetrySettings provider_retry;
    std::string session_db_path;
    LoggingSettings logging;
};

// Pure. Every field is optional; missing fields take the struct's own default.
// Cross-field rules are checked only within one section: one compaction
// trigger kind, provider_retry's max_delay_ms not below base_delay_ms, and
// retention_defaults naming defined retention classes. Nothing that needs
// another file: an empty default_model is only an error later, when a
// session needs a model nobody chose (the preset registry), and a set one's
// shape and resolution are the startup sanity check's
// (startup/sanity_check.cpp), not this parser's.
SettingsConfig ParseSettingsConfig(const nlohmann::json& doc);

// The file's schema (config::DescribeConfig over the parser above) -- for
// /config's settings.json form -- and "" when ParseSettingsConfig accepts
// `doc`, else its message. Defined beside the parser on purpose: describe
// mode is a thread-local in config_reader, and a caller in another binary
// holds its own copy of it.
nlohmann::json DescribeSettingsConfig();
std::string ValidateSettingsConfig(const nlohmann::json& doc);

// Thin: reads the file and parses it. Throws if the file is missing or isn't
// valid JSON.
SettingsConfig LoadSettingsConfig(const std::filesystem::path& path);

}  // namespace minimal::config

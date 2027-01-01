#pragma once

// The domain vocabulary Session emits on its event sink. rpc::ToProto
// translates each alternative to v1::ServerEvent's oneof -- this header must
// never include anything from rpc/ or any generated proto header, or the
// inversion the type exists for is undone at the include level.
//
// EVERY PAYLOAD IS AN OWNED VALUE, never a reference -- same discipline as
// TurnSummary/ToolInvocation in session_observer.hpp, and for the same
// reason: a sink may run the translation on a thread that outlives the call
// that produced the event.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>

#include "minimal/agent/loop_types.hpp"
#include "minimal/commands/command.hpp"
#include "minimal/llm/chat.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/llm/stream_event.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::agent {

// Live (tail-only) tool stdout. Distinct from ToolLifecycleEvent's
// start/finish brackets -- this is the output in between.
struct ToolOutputDelta {
    std::string tool_use_id;
    std::string chunk;
};

// commands::CommandResult alone cannot cross to the wire: the wire's
// CommandResult.request_id correlates back to the client's
// CommandInvocation, but that id lives on QueuedCommand, not on the outcome
// a Command returns. This pairs them back together for the one place that
// needs both.
struct SessionCommandResult {
    std::string request_id;
    commands::CommandResult result;
};

// A session was launched under this one (SessionLaunchedEvent): emitted on
// every live session above it in its unit -- for a run outside any unit (not
// owned), on its launcher alone -- before an owned run produces its first
// event -- attaching to an owned run is a client protocol obligation
// (ARCHITECTURE.md "Session lifetime").
struct SessionLaunched {
    std::string session_id;
    std::string launched_by_session_id;
    std::string root_session_id;  // "" outside any unit
    int depth = 0;
    std::string title;
    std::string agent_preset;
    bool owned = false;
    bool focus = false;
    // This launch's (SessionRegistry::NextLaunchGeneration): a client hearing
    // it on several streams orders and dedupes by it.
    std::uint64_t generation = 0;
};

// The launched run stopped running for the sessions it was announced to:
// its owned task ended (the session stays open), or the session ended.
struct SessionLaunchEnded {
    std::string session_id;
    std::string launched_by_session_id;
    std::string root_session_id;
    // A task's end: that task's stop reason. A session's end: Cancelled when
    // the session was owned (a task pending or running, which the end cut
    // short), else Unknown.
    llm::StopReason stop_reason = llm::StopReason::Unknown;
    bool session_ended = false;
    std::uint64_t generation = 0;  // the launch it ends
};

// Session metadata changed server-side (name, or the full E-additions set at
// attach time). `partial`: true means only `name`, `paused` and (when set)
// `retention` are meaningful -- the other fields are the zero value and must
// not overwrite what the client already has for them. `paused` is set on
// every emission (a bool has no "absent" encoding on the wire), so it is
// authoritative even on a partial.
struct SessionMetadataChanged {
    std::string name;
    std::string agent_preset;
    // The preset's display name (its frontmatter `name:`) beside the key;
    // "" on a partial, and for a preset built by hand (tests).
    std::string agent_preset_name;
    std::string model;
    std::string permission_mode;
    std::int64_t context_window_tokens = 0;
    // The pause state (SetPausedEvent). Set on every full metadata emission so
    // a status bar's paused indicator survives /agent and run-mode changes.
    bool paused = false;
    bool partial = false;
    // Set when the retention class changed (/retention): the wire event's
    // retention fields. Absent on every other emission, which leaves the
    // client's last-announced class standing.
    struct Retention {
        std::string retention_class;
        std::string source;
        std::int64_t seconds = -1;
        bool unknown = false;
    };
    std::optional<Retention> retention;
};

// The session was terminated server-side. Must be emitted before the
// transport queue closes, on every terminate path.
struct SessionEnded {};

// Nothing left to run on the session's own initiative (SessionIdleEvent).
// Emitted by the registry's sweep, not the worker: what makes a session idle
// (a task ending, a child finishing) mostly happens off the worker thread.
struct SessionIdle {};

// The transcript was rewound (truncated_to_seq >= 0) or redone
// (truncated_to_seq == -1). active_last_seq mirrors SessionRewoundEvent.
struct SessionRewound {
    std::int64_t truncated_to_seq = 0;
    std::int64_t active_last_seq = 0;
};

// One turn reached a natural stop. Deliberately NOT agent::TurnSummary:
// TurnSummary is the plugin-facing SessionObserver payload (first_seq,
// tool_names_invoked, ...) assembled separately over the same TurnResult --
// this is the wire's narrower shape (mirrors TurnCompletedEvent exactly).
struct TurnCompleted {
    llm::StopReason stop_reason = llm::StopReason::Unknown;
    llm::Usage usage;
    bool hit_max_turns = false;
    // True when `usage` is the token counter's figure for the request rather
    // than a backend-reported count (the zero-usage proxy gap). Clients render it;
    // nobody prices it.
    bool usage_estimated = false;
    // A tool's structured turn result (tools::ToolResult::turn_result),
    // serialized whole; empty = the turn produced none. Only the durable run
    // record is bounded: it drops one over session::kRunRecordResultCapBytes.
    std::string result_json;
    // The reason a tool finished the turn as failed
    // (tools::ToolResult::turn_failure); empty = it did not.
    std::string result_failure;
    // A plugin stopped the turn (StopReason::Guarded): which, and its stop
    // code ("" when it gave none; stop_code.hpp). Empty otherwise.
    std::string stop_plugin;
    std::string stop_code;
    // "<provider>/<model>" of the fallback that served the turn; empty when
    // the session's own model did (TurnResult::fallback_model).
    std::string fallback_model;
};

// The ad-hoc refusal/error sites (backlog full, malformed rewind, hook veto,
// MCP server disabled, ...) that today all hardcode
// category=LLM_ERROR_CATEGORY_UNSPECIFIED / no http_status / is_retryable=
// false -- only `message` ever varies. A real provider error is llm::LlmError
// (below), never this: SessionError exists so these sites don't have to
// misuse LlmError's exception-typed constructor for something that isn't a
// provider error.
struct SessionError {
    std::string message;
    // Set on the error announcing a plugin's stop (StopReason::Guarded): the
    // plugin, and its stop code ("" when it gave none; stop_code.hpp).
    std::string stop_plugin = {};
    std::string stop_code = {};
    // The submission this refuses (QueuedTurn::request_id); "" otherwise.
    std::string request_id = {};
};

// Something the user should know that is NOT a failure (wire: NoticeEvent):
// the run goes on, and nothing about it failed. A client shows it, and a
// headless run neither fails nor exits non-zero for it -- sent as a
// SessionError, the untrusted-directory notice turned every successful
// `minimal run` in such a directory into exit 3.
struct SessionNotice {
    std::string message{};
    // Set when the notice announces a provider retry (wire:
    // NoticeEvent.retry), so a client can drop the failed attempt's partial
    // output instead of printing the retried response after it.
    std::optional<ProviderRetry> retry{};
    // Set when it announces a per-turn model fallback (wire:
    // NoticeEvent.fallback); supersedes the failed attempt's output the same
    // way.
    std::optional<ProviderFallback> fallback{};
};

// A user turn was ACCEPTED (not yet running -- the seed user row persists
// only when the worker pops it). The per-session monotonic id is what a
// client addresses a per-message cancel at.
//
// steered=true means the turn arrived while the agent was MID-TURN and was
// routed onto the injection queue instead (real-time steering): it will be
// appended at the next tool-result boundary of the running turn and reach
// the model in the very next request. CancelQueuedTurn still withdraws it
// until that flush takes it.
struct TurnQueued {
    std::uint64_t turn_id = 0;
    std::string text;
    bool steered = false;
    std::string request_id = {};   // QueuedTurn::request_id
};

// A queued turn left the work queue without running: cancelled by id, or
// flushed by a CancelTurn{include_queued}. `removed = false` answers a
// CancelQueuedTurn whose turn had already been popped -- it must run.
struct TurnCanceled {
    std::uint64_t turn_id = 0;
    bool removed = false;
};

// A queued turn left the work queue and is now RUNNING. A client's echo of
// it stops reading "queued": it is the prompt the live output answers.
struct TurnStarted {
    // 0: a turn the server started itself (a wake, a resume), which no
    // TurnQueued announced.
    std::uint64_t turn_id = 0;
};

using SessionEvent = std::variant<llm::StreamEvent, ToolLifecycleEvent, tools::BackgroundTaskEvent,
                                  llm::LlmError, SessionCommandResult, ToolOutputDelta,
                                  SessionLaunched, SessionLaunchEnded, SessionMetadataChanged,
                                  SessionEnded,
                                  SessionRewound, TurnCompleted, SessionError, TurnQueued,
                                  TurnCanceled, TurnStarted, CompactionEvent, SessionIdle,
                                  SessionNotice>;

// Returns whether the transport accepted the event -- mirrors
// EventBroadcaster::Publish's own return exactly (false only means the
// broadcaster is closed, i.e. the session is terminating). Not void: several
// call sites warn on a dropped event, and the stream event path uses the
// return value to abort an in-flight provider request when a race loses to
// Terminate between the IsCancelled() check and the publish.
using SessionEventSink = std::function<bool(const SessionEvent&)>;

}  // namespace minimal::agent

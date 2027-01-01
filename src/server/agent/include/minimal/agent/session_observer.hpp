#pragma once

// The one extension point for REACTING to harness events, as opposed to
// providing an implementation of something. Session naming, turn-completion
// notifications, git auto-commit, usage tracking, external audit sinks.
//
// OnSessionEnded is not optional garnish. Any plugin holding per-session state
// leaks it for the process lifetime without one -- tools-bash holding a cwd/env
// map is the concrete case, since sessions terminate and nothing else would tell
// the plugin. See ARCHITECTURE.md "SessionObserver -- observe and react".

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/types.hpp"
#include "minimal/tools/background_task_event.hpp"

namespace minimal::agent {

struct SessionInfo {
    std::string session_id{};
    // The session that launched this one -- its process (a `minimal run`)
    // or its model (a child session) -- "" when nothing did. A child session
    // also names the top of the unit it runs in and its depth under it (1 =
    // that session's own child); anything else is its own unit: "" and 0.
    std::string launched_by_session_id{};
    std::string root_session_id{};
    int depth = 0;
    std::string name{};
    std::string agent_preset{};
    std::filesystem::path project_root{};
    // The run group it runs in ("" for none), as at its creation.
    std::string group_id{};
};

// The providers.json entry a billed request went to, for an observer that
// prices by who served it: a model id alone does not say whether the call
// went to a cloud platform or to a server on the operator's own machine
// serving a model of the same name. Core reads none of it.
struct RequestProvider {
    // The entry's name (ModelRef::provider); "" when unknown.
    std::string name;
    // The entry's url, as configured.
    std::string url;
    // The model's row in the provider's last discovered listing
    // (llm::DiscoveredModel::metadata), in the backend's own shape -- where a
    // platform reports the model's price. Null when the model was not
    // listed (a static model, one taken on trust). Shared: never copied per
    // round.
    std::shared_ptr<const nlohmann::json> listing;
};

// One model's share of a turn (TurnSummary::usage_by_model): a turn that
// fell back to another model mid-turn (settings `fallback_models`) was served
// by more than one, each billed at its own rate.
struct ModelUsage {
    // The request's model and where it went, as TurnSummary::model/provider.
    std::string model;
    RequestProvider provider;
    // The sum over this model's rounds of the turn; estimated rounds
    // contribute nothing.
    llm::Usage usage;
    // False when the sum is a lower bound: one of this model's rounds went
    // unreported, or the turn failed (TurnSummary::turn_usage_fully_reported).
    bool fully_reported = true;
};

struct TurnSummary {
    std::int64_t first_seq = 0;
    std::int64_t last_seq = 0;
    llm::StopReason stop_reason = llm::StopReason::Unknown;
    llm::Usage usage;
    std::chrono::milliseconds duration{0};
    std::vector<std::string> tool_names_invoked;
    // The model the turn's provider calls were made with (the request's model):
    // its last round's, when a fallback switched models mid-turn (see
    // usage_by_model). A usage-tracking observer cannot price a turn without
    // it: /model can switch mid-session, so the preset or provider entry alone
    // underdetermines the rate.
    std::string model;
    // Where the turn's requests went: the provider `model` was served by.
    RequestProvider provider;
    // True when `usage` is the token counter's figure for the request rather
    // than a backend-reported count (the zero-usage proxy gap). It describes the
    // last round only; a pricing observer keys off turn_usage and
    // turn_usage_fully_reported below, which cover every round.
    bool usage_estimated = false;
    // The turn's CUMULATIVE usage: the sum across every provider round of the
    // turn (each round is a separately-billed request, so summing is what
    // cost accounting needs -- `usage` above is deliberately the LAST round's
    // occupancy-shaped count). Rounds whose usage was estimated (unreported)
    // contribute nothing to the sum.
    llm::Usage turn_usage;
    // False when the sum above is a lower bound: ANY round of the turn went
    // unreported (estimated), or the turn FAILED -- its billed rounds are
    // still summed, but the request that failed may have billed as well. A
    // pricing observer may price the sum, but must not present it as whole.
    bool turn_usage_fully_reported = true;
    // turn_usage split by the model that served it, in the order the models
    // first answered: one entry for a turn on one model, one per model when a
    // fallback took over mid-turn. The entries sum to turn_usage. Empty for a
    // turn no model answered (it failed or was refused before its first
    // response): turn_usage and `model` describe it then. A pricing observer
    // prices each entry at its own model's rate.
    std::vector<ModelUsage> usage_by_model;
    // The structured result a tool finished the turn with
    // (tools::ToolResult::turn_result); nullopt when none did.
    std::optional<nlohmann::json> turn_result;
    // The turn's identity (RoundUsage::turn): its rounds carried the same
    // number. 0 for a turn that never ran (a prompt a turn gate rejected).
    std::uint64_t turn = 0;
};

// One provider round answered inside a still-running turn (AgentLoop fires it
// the moment a response lands, NOT at turn end). The sanctioned channel for
// usage that must be visible MID-turn -- a cost tracker showing a running
// total while tools run, including while subagents run -- without waiting for
// OnTurnCompleted's turn-granular summary.
struct RoundUsage {
    // The request's model (the same name TurnSummary::model carries, so a
    // per-model rate resolves identically for rounds and turns).
    std::string model;
    // The provider it went to (TurnSummary::provider).
    RequestProvider provider;
    // This round's usage only -- one provider request, never cumulative.
    llm::Usage usage;
    // True when `usage` is the token counter's figure for the request rather
    // than a backend-reported count (the zero-usage proxy gap). Same rule as
    // TurnSummary::usage_estimated: an estimated count is not a reported one,
    // so a pricing consumer must record the round's EXISTENCE but not its
    // tokens.
    bool usage_estimated = false;
    // Which turn of the session the round belongs to: unique within the
    // server process and increasing (from 1), so a session resumed in the
    // same process never reuses one; the same number the turn's
    // TurnSummary::turn and RoundGateRequest::turn carry. A consumer keeping
    // rounds until their turn completes keys them by it, so a completion
    // still queued for an earlier turn never drops a later turn's rounds.
    std::uint64_t turn = 0;
};

// A provider call made OUTSIDE a turn's rounds and billed all the same: the
// compaction summarizer (auto, on overflow, or /compact between turns) --
// often the largest request a session makes. `purpose` names it
// ("compaction"); the channel is generic so another internal call can report
// itself the same way.
struct BilledCall {
    // The request's model: compaction.compaction_model's when one served the call, so a
    // per-model rate prices it right.
    std::string model;
    llm::Usage usage;
    // As RoundUsage::usage_estimated: an estimated count is not a reported
    // one -- record that the call happened, never price its tokens.
    bool usage_estimated = false;
    std::string purpose;
    // The provider that served the call: compaction.compaction_model's when
    // one did.
    RequestProvider provider;
};

struct ToolInvocation {
    std::string tool_use_id;
    std::string tool_name;
    std::string summary;
    bool is_error = false;
    std::chrono::milliseconds duration{0};
    // The same labels core.pre_tool_use carries (ToolExecutor::hook_labels):
    // the permission key (never an alias) and the plugin that owns the tool
    // ("" for core's own; "mcp" for MCP tools).
    std::string permission_key;
    std::string plugin;
};

// EVERY PAYLOAD IS AN OWNED VALUE, never a reference. Observers run later, on
// the registry's one ordered dispatch thread (session_observer_registry.hpp),
// so a `const std::vector<Message>&` would dangle. That is also
// why the payloads are deliberately small: rather than copying turn content for
// every observer that does not want it, an observer that needs content will
// query by seq range through SessionReader (which lands with SQLite storage).
//
// HARD CONSTRAINT: observers must never wedge a turn. They return void and
// cannot veto -- vetoing is PermissionChecker's job -- and they are dispatched
// fire-and-forget, never awaited.
class SessionObserver {
public:
    virtual ~SessionObserver() = default;
    virtual void OnSessionCreated(const SessionInfo&) {}
    // Per provider round inside a live turn (see RoundUsage). Fires BETWEEN
    // OnSessionCreated and OnTurnCompleted for the same session, on the same
    // ordered dispatch thread -- ordering an observer can rely on.
    virtual void OnProviderRound(const SessionInfo&, const RoundUsage&) {}
    virtual void OnTurnCompleted(const SessionInfo&, const TurnSummary&) {}
    virtual void OnToolExecuted(const SessionInfo&, const ToolInvocation&) {}
    // The session's transcript was rewound (truncated_to_seq >= 0: the cut
    // landed before that seq) or redone (-1: the discarded tail came back).
    // This is the seam a file-checkpointing plugin keys on: it maps its own
    // file snapshots to tool-invocation seqs (via OnToolExecuted) and restores
    // the snapshot at the cut when notified. Core never restores files.
    virtual void OnSessionRewound(const SessionInfo&, std::int64_t /*truncated_to_seq*/) {}
    virtual void OnSessionEnded(const SessionInfo&) {}
    // A billed provider call outside the turn rounds (see BilledCall). Same
    // ordered dispatch; may arrive between turns (a /compact).
    virtual void OnBilledCall(const SessionInfo&, const BilledCall&) {}
    // A background task (work a tool started that outlives the call) changed
    // state -- the same event the session's wire carries, tool_name stamped.
    // Same ordered dispatch, and only while the session lives: none arrives
    // after OnSessionEnded, which itself means every still-running task is
    // being killed (their KILLED events are not observed).
    virtual void OnBackgroundTask(const SessionInfo&, const tools::BackgroundTaskEvent&) {}
    // The session can never be reopened: deleted (`minimal sessions delete`,
    // a group's delete, a run record pruned away), or its transcript purged
    // by retention (what is left is a run record, which no resume reopens).
    // A plugin that PERSISTS per-session state -- plugin storage keyed by the
    // session id -- drops it here; OnSessionEnded is not that moment, since an
    // ended session is resumed from the store. No session is live under the
    // id; only the id is known. Same ordered dispatch; dropped like any
    // notification when the queue is full, so a plugin's own sweep of ids it
    // no longer finds stays the backstop.
    virtual void OnSessionDeleted(const std::string& /*session_id*/) {}
};

}  // namespace minimal::agent

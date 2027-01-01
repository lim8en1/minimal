#pragma once

// What a command is allowed to reach.
//
// SessionControl is an INTERFACE rather than `Session&` for two reasons. It
// keeps commands/ from depending on agent/Session (which would be a cycle, since
// the session builds and runs these), and it means a command can be tested
// against a fake without a worker thread, a provider and a transcript store.
//
// WHAT IS DELIBERATELY ABSENT is as much of the design as what is present:
//
//   - No bash session state. Bash is a plugin and owns its own per-session
//     cwd/env; the state is reachable only through the sanctioned channel --
//     ServiceRegistry::Find against the provider's interface header -- which is
//     why /restart-shell lives in tools-bash: a command belongs to the plugin
//     that owns the state it touches. Services are the way TO ASK for state;
//     this context still hands out no blanket reach into other plugins.
//   - No SessionRegistry. /new and /attach would need it, and they are deferred
//     to the TUI (track E) where a client can act on the result. Handing every
//     command the power to create sessions before anything can attach to one
//     would be surface built ahead of its consumer.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/preset_fwd.hpp"
#include "minimal/commands/confirmation_broker.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/tools/fwd.hpp"

namespace minimal::commands {

class CommandRegistry;

// What SessionControl::ReloadPrompt found and did (/reload).
struct PromptReload {
    // Non-empty: the rebuild failed -- a preset or prompt that does not
    // load, a provider that cannot be reached -- and the session is
    // unchanged; or, with `partial`, the swap threw after it began and the
    // session is not as it was. The reason names the preset or prompt,
    // never a path.
    std::string error;
    bool partial = false;
    // Each reloadable cache's refresh (agent::ReloadRegistry), in order:
    // what changed, and what it could not load. Process-wide: every
    // session reads the refreshed caches from now on.
    struct Cache {
        std::string name;
        std::vector<std::string> changed;
        std::vector<std::string> problems;
    };
    std::vector<Cache> caches;
    // This session's request, before and after. Empty differences: the
    // request is byte-identical, and the provider's prompt cache still
    // covers it.
    std::size_t system_bytes_before = 0;
    std::size_t system_bytes_after = 0;
    bool system_changed = false;
    std::vector<std::string> tools_added;
    std::vector<std::string> tools_removed;
    std::vector<std::string> tools_changed;  // same name, new description or schema
    // Context sections by title (project instructions, memory, ...).
    std::vector<std::string> sections_added;
    std::vector<std::string> sections_removed;
    std::vector<std::string> sections_changed;
    bool compression_prompt_changed = false;
    // The compaction strategy the session compacts with, before and after
    // (the preset's, else the settings-level one; "" the built-in). A
    // change moves the strategy's request tools in the lists above.
    std::string compaction_strategy_before;
    std::string compaction_strategy_after;
    // The next request's size (system, tools and history, counted by the
    // session's token counter): what it re-sends without the provider's
    // prompt cache once the request changed. nullopt: no counter can say.
    std::optional<std::int64_t> next_request_tokens;
    // Live sessions this one launched (their names), which the reload left
    // alone: each reloads in its own tab.
    std::vector<std::string> launched_sessions;

    bool request_changed() const {
        return system_changed || !tools_added.empty() || !tools_removed.empty() ||
               !tools_changed.empty();
    }
};

// The session, as much of it as a command may touch. Implemented by
// agent::Session.
//
// EVERY METHOD HERE IS WORKER-THREAD ONLY unless its own comment says otherwise,
// and that is what makes the mutating ones safe without a lock: a command that
// changes session state does not run beside a turn (RunsBesideTurn()), so it
// is queued and run by the worker between turns -- the same thread that reads this state when building the next
// request. The exceptions (preset_snapshot) return copies and are safe anywhere.
class SessionControl {
public:
    virtual ~SessionControl() = default;

    virtual const std::string& session_id() const = 0;

    // The session's project root -- the confinement boundary, and the anchor
    // for project-local discovery (agents/, skills/, commands/). Never empty
    // for a real session: CreateSession requires it. Empty is legal for test
    // fakes and means "no project scope" everywhere it is consumed.
    virtual std::filesystem::path project_root() const = 0;

    // Folds the oldest history into one summary now (the /compact path),
    // with `prompt_override` as the compression prompt for this call only.
    // The number of messages folded, or nullopt when nothing was compacted
    // (the reason is logged where it was decided).
    virtual std::optional<std::size_t> CompactNow(std::string_view prompt_override = {}) = 0;
    // Forgets the working history (the transcript on disk is kept). Returns
    // how many messages the model no longer sees.
    virtual std::size_t ClearHistory() = 0;
    // The permission gate, for commands that inspect or revoke what it allows.
    virtual tools::PermissionInspector& permissions() = 0;

    // The preset this session is actually running: the registry's copy with any
    // model override already applied.
    //
    // WORKER-THREAD ONLY -- it returns a reference into state ApplyPreset
    // rewrites, so only a mutating command (which the worker runs between turns)
    // may hold it. A beside-turn command executes on the RPC layer's pool, not the
    // worker, and must use preset_snapshot() below.
    virtual const agent::AgentPreset& preset() const = 0;

    // A copy taken under the session lock; safe from any thread. This is what a
    // beside-turn command reads.
    virtual agent::AgentPreset preset_snapshot() const = 0;

    // Replaces it, in the session AND in the loop -- there are two copies, and a
    // command updating only one is a bug that shows up a turn later. Returns
    // why it did not take -- its provider could not be reached -- leaving the
    // session unchanged; empty when it took. The reason is the operator's, for
    // the command's answer.
    virtual std::string ApplyPreset(agent::AgentPreset preset) = 0;

    // The user's explicit model choice, if any. Owned by the session rather than
    // living in the preset, because it has to SURVIVE /agent re-resolving that
    // preset: a preset supplies a default, a user selection is a decision.
    virtual const std::optional<common::ModelRef>& model_override() const = 0;
    virtual void set_model_override(std::optional<common::ModelRef> ref) = 0;

    // /reload: brings this session's prompt and tools in step with the files
    // on disk -- every reloadable cache refreshed, the preset resolved again
    // (same key, same model), the starter's prefix and the context sections
    // read again -- committed at once, or not at all. The run mode, grants,
    // withheld tools, model choice and transcript are the session's and stay.
    // The default: not supported here.
    virtual PromptReload ReloadPrompt() {
        PromptReload result;
        result.error = "this session cannot reload its prompt";
        return result;
    }

    // Renames this session (/rename): persists the name and notifies every
    // attached client via a partial SessionMetadataEvent, so tab labels
    // refresh. Returns false when the name is empty or the write failed; the
    // caller surfaces that as a command error. Unlike the titler's rename
    // seam, a USER rename is unconditional -- it clobbers any previous name
    // and stamps name_source='explicit', which is what makes a later titler
    // pass skip the session.
    //
    // Safe from any thread (beside-turn commands run on the RPC pool): the
    // in-memory half synchronizes on the session mutex and the database
    // serializes its own writers.
    virtual bool RenameSession(const std::string& name) {
        (void)name;
        return false;  // a control surface that never grew the feature refuses
    }

    // Retention (/retention): the class this session's transcript is kept
    // under -- a subagent's is its root's -- where it came from, and the
    // classes the server defines (keep first; seconds -1 = forever, 0 =
    // purged when the session ends). nullopt: retention is not available
    // here (a control surface that never grew it, or a store failure).
    struct RetentionClassInfo {
        std::string name;
        std::int64_t seconds = -1;
    };
    struct RetentionInfo {
        std::string retention_class;
        std::string source;          // flag | preset | group | default | user
        std::int64_t seconds = -1;   // the class's current duration
        bool unknown = false;        // the class names nothing the settings define
        std::vector<RetentionClassInfo> classes;
    };
    virtual std::optional<RetentionInfo> Retention() const { return std::nullopt; }
    // Sets the class (on a subagent, its root's) and re-announces it to the
    // attached clients. False with `error` for an unknown class or a refused
    // write.
    virtual bool SetRetention(const std::string& retention_class, std::string* error) {
        (void)retention_class;
        if (error != nullptr) *error = "retention is not available here";
        return false;
    }

    // A predicate a long-running command polls to notice the user cancelling
    // (CancelTurn) or the session terminating while it runs -- the same
    // signal that ends a turn, scoped to "since this probe was made", so a
    // cancel that ended an EARLIER turn does not pre-cancel the command. Make
    // it at the start of Execute; use it only within that call. The default
    // never fires (a control surface that never grew the feature).
    virtual std::function<bool()> CancelProbe() const {
        return [] { return false; };
    }

    // Submits a user turn on this session -- the ONE sanctioned path by which a
    // PromptShorthandCommand's content reaches the model (docs/EXTENSIBILITY.md
    // 4.4): as the submitted turn itself, appended to history and answered like
    // any other turn, never as a command result. Same queue and contract as a
    // client-submitted turn.
    virtual bool SubmitTurn(std::string text) = 0;

    // SubmitTurn with PER-TURN model/agent overrides: the turn runs on the
    // given model ("<provider>/<model>", already split by the caller) and/or
    // agent preset, resolved at pop; the session's sticky choices are
    // untouched. Default ignores the overrides and submits a plain turn, so a
    // control surface that never grew the feature degrades rather than
    // diverges; Session overrides it for real.
    virtual bool SubmitTurnWithOverrides(std::string text,
                                         const std::optional<common::ModelRef>& model,
                                         const std::string& agent_preset) {
        (void)model;
        (void)agent_preset;
        return SubmitTurn(std::move(text));
    }
};

// A command's own long-running work -- a script it runs before it decides
// what to do -- shown live in the client the way a tool call's row is
// (spinner, elapsed time, output tail). Keyed by a run id the command picks,
// unique within one invocation. Display only: never a tool call, never
// persisted, never a SessionObserver's OnToolExecuted. Calls for one run may
// come from any single thread; a reporter is used only within the Execute
// that received it. The default reports nowhere (no session, a test fake).
class RunReporter {
public:
    virtual ~RunReporter() = default;
    // `label` names the row ("/deploy branch"); `summary` is what runs.
    virtual void Started(std::string_view run_id, std::string_view label,
                         std::string_view summary) {
        (void)run_id;
        (void)label;
        (void)summary;
    }
    // Raw output as it arrives; a character split across chunks is fine.
    virtual void Output(std::string_view run_id, std::string_view chunk) {
        (void)run_id;
        (void)chunk;
    }
    virtual void Finished(std::string_view run_id, bool is_error) {
        (void)run_id;
        (void)is_error;
    }
};

class CommandContext {
public:
    // `session` is NULLABLE: a sessionless invocation (DispatchSessionless)
    // passes nullptr, and only a Sessionless<> command may be dispatched that
    // way -- the dispatcher refuses everything else before Execute, so a
    // session-bound command can never observe the null. Commands reach the
    // session through session() (asserts non-null); a sessionless-capable one
    // branches on has_session() first.
    // `project_commands` is NULLABLE: the project-scoped half of the catalog
    // this invocation's session sees (ProjectCommandSource), null when there
    // is no session or no project scope. A command that lists or explains
    // other commands (/help) reads it through EffectiveCatalog/FindEffective,
    // so it sees exactly what dispatch runs.
    CommandContext(SessionControl* session, const agent::PresetCatalog& presets,
                   ConfirmationBroker& confirmations, common::Logger& logger,
                   const CommandRegistry* project_commands = nullptr)
        : session_(session),
          presets_(presets),
          confirmations_(confirmations),
          logger_(logger),
          project_commands_(project_commands) {}

    // The session, as much of a command may touch. Implemented by agent::Session.
    // ONLY legal when has_session() -- a Sessionless<> command must branch first.
    SessionControl& session() {
        assert(session_ != nullptr && "session() on a sessionless CommandContext");
        return *session_;
    }
    SessionControl* session_if() const { return session_; }
    bool has_session() const { return session_ != nullptr; }

    const agent::PresetCatalog& presets() const { return presets_; }
    const config::ProvidersConfig& providers() const { return presets_.providers(); }
    ConfirmationBroker& confirmations() { return confirmations_; }
    common::Logger& logger() { return logger_; }
    const CommandRegistry* project_commands() const { return project_commands_; }

    // Where this invocation's own long-running work is shown (RunReporter).
    // Always usable: a context nobody wired reports nowhere.
    RunReporter& runs() {
        static RunReporter kNowhere;
        return runs_ != nullptr ? *runs_ : kNowhere;
    }
    void set_run_reporter(RunReporter* runs) { runs_ = runs; }

private:
    SessionControl* session_;
    const agent::PresetCatalog& presets_;
    ConfirmationBroker& confirmations_;
    common::Logger& logger_;
    const CommandRegistry* project_commands_;
    RunReporter* runs_ = nullptr;
};

}  // namespace minimal::commands

#pragma once

// core.child_sessions: the one way a plugin starts a CHILD SESSION -- a
// session another session's model launched and that its parent owns while its
// task runs (the subagents plugin's spawn_subagent is the first consumer) --
// or gives an existing child a new task (Continue).
// Reached through ServiceRegistry::Find(kChildSessionServiceName); core is
// the provider (agent/child_sessions.hpp), header-only and pure virtual here
// like every other service.
//
// The split: core owns the MECHANISM a child needs to be attached and run --
// everything below that Start does -- and the caller owns every POLICY about
// when, how many and what for (an allow-list, a spawn permission, limits,
// depth, the model chain, result wording, task events, hooks).
//
// ROLE IS NOT INHERITED, STANCE IS. A child runs under its own preset's tools
// and rules, resolved with the operator's config like any session's: what it
// may do comes from that trusted definition, never from its parent's (a
// read-only orchestrator spawns executors that write). It inherits the
// parent's stance -- the run mode the user picked, allow-only and bypass
// included -- and nothing of its role: not its rules, not its tools, not its
// session grants. Whether a parent may start a given child at all is the
// caller's permission to decide, before it calls Start.
//
// Start does, in order:
//
//   1. resolves the child's preset (the parent's own when none is named) for
//      the parent's project, with the model rule below, and reads the
//      system prefix;
//   2. hands it to `prepare`, which may refuse it or rewrite the task;
//   3. activates its tool-source members (one that cannot come up refuses
//      the start: a child never starts crippled);
//   4. records the row as a launched run of the parent that joins its unit
//      (root, depth one below the parent's, the root's retention class --
//      rolled back if the session cannot be built), and builds the session:
//      the parent's run mode, `withheld_tools`, the parent's run (group, run
//      options), the advisor when permissions.advisor_inherit says so;
//   5. announces it (SessionLaunched) on the stream of every live session
//      above it in its unit -- the client's attach obligation starts there --
//      calls `on_started`, and submits the task as a SEEDED turn
//      (Session::SubmitSeededTurn: no user-prompt hook, turn gates or
//      @-mention expansion -- the text is a model's, not a user's).
//
// While its task turn runs the child is OWNED: exempt from the initial-attach
// guard, holding its owner busy, and ended with it (a terminated owner
// terminates what it owns). on_finished fires once, for that turn, and the
// end is announced (SessionLaunchEnded). After it the child is a session like
// any other for the person in its tab: their turns, commands and rewinds run
// there, and none reaches the parent -- until a Continue gives it a new task.

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/llm/chat.hpp"

namespace minimal::agent {

inline constexpr const char* kChildSessionServiceName = "core.child_sessions";

// How a child's one turn ended: TurnResult's public part.
struct ChildOutcome {
    llm::StopReason stop_reason = llm::StopReason::Unknown;
    std::string final_text;
    // A tool ended the turn with a structured result, or as failed (the node
    // plugin's submit_result / report_failure).
    std::optional<nlohmann::json> turn_result;
    std::optional<std::string> turn_failure;
    // The turn threw: what went wrong, and whether the same request may
    // succeed later (a provider error that outlasted its retries).
    struct Error {
        std::string message;
        bool transient = false;
    };
    std::optional<Error> error;
    // The turn used its whole round bound: its last round ran without tools
    // (or with only the ending ones), whether or not it then answered.
    bool hit_max_turns = false;
};

// What the child will be, handed to ChildSpec::prepare before anything about
// it exists.
// Valid only during the prepare call it is handed to.
struct ChildPlan {
    const std::string& preset_key;  // the resolved preset's key (file stem)
    const AgentPreset& preset;      // resolved; the system prefix is the session's, not in it
    std::optional<int> max_turns;   // the effective round bound; nullopt: none
};

struct ChildSpec {
    // A live session: the caller's ToolContext::session_id. For a Continue,
    // the session that gives the child its task and owns it while it runs.
    std::string parent_session_id;
    std::string agent_preset;       // preset key; empty: the parent's own

    // The model: `model` wins. Without it, the preset's own `model:` stands
    // when it declares one; else `default_model` when it resolves (one that
    // does not is logged and skipped); else the parent's model. Not the
    // per-turn fallback (settings `fallback_models`), which the child's own
    // preset or the settings give it.
    std::optional<common::ModelRef> model;
    std::optional<common::ModelRef> default_model;

    std::string task;  // the seed turn's text (prepare may rewrite it)
    // A bound on the child's tool rounds, at least 1. The preset's own
    // `steps` stays a ceiling: this may lower it, never raise it. nullopt (or
    // a value below 1): the preset's.
    std::optional<int> max_turns;
    // The bare name of a prompt under the config dir's prompts/ (plain
    // Markdown) the child's system prompt starts with, ahead of its preset's;
    // "" none. A property of the child session, kept on its row: read from
    // disk at the start and again whenever the child's prompt is rebuilt (a
    // resume, /reload in its tab), and kept across /agent there. An absent
    // file is no prefix; an unreadable one refuses the start (kUnavailable).
    std::string system_prefix_prompt;
    // Declared tool names the child is never offered and may not run
    // (LoopConfig::withheld_tools). Not the parent's: role is not inherited.
    std::vector<std::string> withheld_tools;

    // The started-event fields (the client opens the child's tab with them):
    // a label, and whether the tab takes focus. A started child is also
    // named from the title (agent::DefaultSessionName), never from its seed.
    std::string title;
    bool focus = false;

    // Optional. Called once the preset is resolved, before
    // anything exists: return a non-empty text to refuse the start (Start
    // returns it as kRefused), or "" to go on, after rewriting `task` if the
    // caller needs the plan to word it. On the thread that called Start.
    std::function<std::string(const ChildPlan& plan, std::string& task)> prepare;
    // Optional. Called once the child exists and is announced, before its
    // turn is submitted -- what the caller says or wires about the child goes
    // here, so it cannot trail the child's own events. On the thread that
    // called Start; must not block. It may call Terminate, not Start.
    std::function<void(const std::string& child_id)> on_started;
    // Called exactly once for a child Start (or Continue) returned -- never
    // for one that failed -- when its turn ends on any path: an answer, a
    // failure, a cancellation (Terminate, the child's own tab, or its owner
    // ending: the cascade), the server's teardown; always after on_started
    // has returned. On the child's worker or the terminating thread -- or,
    // for an end that came while on_started still ran, on the thread that
    // called Start, right after on_started returns. Must not block on the
    // child.
    std::function<void(const ChildOutcome& outcome)> on_finished;
};

// Why a start failed. The words a model reads are the caller's: core logs its
// own reason for the operator and reports which step refused, with `detail`
// as each kind says -- operator text to log (kUnavailable, kNotRecorded), the
// member that is down (kSourceUnavailable), or prepare's own refusal
// (kRefused), which is the caller's words to begin with.
enum class ChildStartError {
    kNone,
    kParentGone,         // the parent session is not live
    kUnavailable,        // the preset or model cannot be resolved, or the session cannot be
                         // built (or reopened) from them (`detail`: why, for logs)
    kRefused,            // `prepare` refused (`detail`: its text)
    kSourceUnavailable,  // a tool-source member cannot come up (`detail`: the member)
    kNotRecorded,        // the session store could not record the row
    // Continue only:
    kUnknownSession,     // no session has that id
    kNotAChild,          // the session is not a child session (it was not started here)
    kNotLaunchedHere,    // the parent is neither the child's launcher nor above it
    kBusy,               // the child's task is running (it is owned)
    kPruned,             // the child's transcript is gone: only its run record is left
};

// Where a session sits among the runs launched under each other: the top of
// its unit (itself when it tops one) and how deep under it (0 = the top).
struct LaunchPlace {
    std::string root_session_id;
    int depth = 0;
};

struct ChildStart {
    std::string child_id;  // set exactly when error == kNone
    // The preset the start was for: ChildSpec::agent_preset, or the parent's
    // own when that was empty. Set whenever the parent was found live.
    std::string preset_key;
    ChildStartError error = ChildStartError::kNone;
    std::string detail;
};

class ChildSessionService {
public:
    virtual ~ChildSessionService() = default;

    // From a tool call of the parent's (its execute, on whatever thread runs
    // it): the default preset and model are the parent's effective preset's,
    // which hold still only while its turn runs. May block briefly --
    // resolving the preset reads files, and activating tool sources may start
    // processes. Thread-safe: the calls of one round run in parallel, and
    // starts of one parent may overlap. `spec` is consumed: a caller retrying
    // builds a new one. A parent that ends while its child is being started
    // fails the start (kParentGone; the child is ended and its row removed)
    // when Start sees it before the announcement; after it, the child runs
    // its turn out like any non-blocking child.
    virtual ChildStart Start(ChildSpec spec) = 0;

    // Gives `child_id` -- a child session, live or stored, that the parent
    // launched or that runs below it in its unit -- a new task, exactly as
    // Start gives a new child one: the spec means what it means there (the
    // preset that runs the task -- a different one SWITCHES the child to it,
    // sticky, in the same context; the model, by the same rule; the round
    // bound; prepare, on_started and on_finished; title and
    // focus, announced again in SessionLaunchedEvent), consumed as Start
    // consumes it, and the child is owned by the parent until the task ends.
    // The prefix is the child's own, from its start: a Continue's is ignored.
    // A stored child is reopened first, through the resume path, at its
    // stored place (link, root, depth). `withheld_tools` applies to a child
    // reopened here; a live one keeps its own. A child whose task is running
    // is refused (kBusy); a person's turn in its tab is not -- the task waits
    // behind it, unless that tab's backlog is full, which ends the child as a
    // refused seed ends a new one (on_finished reports it). The caller must
    // be the child's launcher or above it in its unit (kNotLaunchedHere).
    // Same threading as Start.
    virtual ChildStart Continue(const std::string& child_id, ChildSpec spec) = 0;

    // Where `session_id` sits: live, or as stored. nullopt for an unknown id.
    // Any thread; reads the store for a session that is not live.
    virtual std::optional<LaunchPlace> PlaceOf(const std::string& session_id) const = 0;

    // Ends a child session, its task running or finished -- a person's work
    // in its tab included: its turn is cancelled and it is torn down, which
    // fires its on_finished (Cancelled) if it had not yet, and so are the
    // runs it owns (the cascade). Children only: a session that tops its own
    // unit is never touched. Unknown or already-ended ids are a no-op. Any
    // thread; joins the child's worker, so never from it.
    virtual void Terminate(const std::string& child_id) = 0;
};

}  // namespace minimal::agent

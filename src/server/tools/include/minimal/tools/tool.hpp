#pragma once

#include <chrono>
#include <filesystem>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/llm/types.hpp"
#include "minimal/session/history_window.hpp"
#include "minimal/tools/prompt.hpp"
#include "minimal/tools/background_task_event.hpp"
#include "minimal/tools/cancel_token.hpp"
#include "minimal/tools/permission_types.hpp"
#include "minimal/tools/tool_references.hpp"

// ToolContext::schedule_injection takes one by value; only a tool that
// schedules an injection needs the complete type (message.hpp).
namespace minimal::llm {
struct Message;
}

namespace minimal::tools {

struct ToolSpec {
    std::string name;
    llm::ToolDefinition definition;
};

struct ToolResult {
    bool is_error = false;
    std::string content_text{};
    // Optional display payload for clients: {"kind": "<kind>", ...}. Never
    // sent to the model -- content_text stays what the model reads and the
    // fallback a client shows when it has no renderer for the kind. Null =
    // absent. Self-contained: a renderer never parses content_text.
    nlohmann::json display = nullptr;
    // Set = this call FINISHES THE TURN with a structured result: the round is
    // answered and persisted as usual, then no provider call follows and the
    // turn completes with StopReason::EndTurn carrying this value (wire:
    // TurnCompletedEvent.result_json). Ignored on an error result. Core never
    // interprets the value; the tool that sets it owns its shape (the node
    // plugin's submit_result validates it against the preset's output schema).
    std::optional<nlohmann::json> turn_result{};
    // Set = this call FINISHES THE TURN as FAILED, with this reason (wire:
    // TurnCompletedEvent.result_failure). The failure counterpart of
    // turn_result: a contract-bound tool (the node plugin's report_failure)
    // reports "the task cannot be done" as a failure, never as a value shaped
    // to pass the contract. Ignored on an error result; a call sets one of
    // the two at most.
    std::optional<std::string> turn_failure{};
};

struct ToolContext {
    // The logger is a reference, so it must come from somewhere at construction;
    // the rest is filled in by whoever builds the context.
    explicit ToolContext(common::Logger& logger) : logger(logger) {}

    std::string session_id;
    std::filesystem::path project_root;

    // The invocation this context belongs to, set by ToolExecutor::Run before
    // execute(). A tool that produces a follow-up tied to its own call -- the
    // subagent-spawn completion is injected as a ToolResultBlock keyed to it --
    // needs the id, and no tool can know it any other way.
    std::string tool_use_id;
    // The key of the preset this turn runs under (AgentPreset::key: the
    // agents/<key>.md stem), for a tool whose subject is a preset -- the
    // subagents plugin's spawn names a child preset, the caller's own by
    // default. Empty when the session's preset has none (a test's).
    std::string preset_key;

    // The active preset's slice of `tool_config` for THIS tool (its
    // config_namespace() key in agents/*.md frontmatter), as plain data so the
    // tools layer stays free of agent-layer types. Null when the tool declares
    // no namespace or the preset declares no slice for it. Points into the agent loop's preset,
    // which is stable for the turn (preset swaps happen on the worker between
    // turns), so it is valid for this invocation only. Work that outlives the
    // call -- a background watcher -- copies what it needs: the next turn may
    // run under another preset, and the session may be gone.
    // Core never interprets the contents: the plugin owns its slice's schema
    // and its merge with its own plugins.json config.
    const nlohmann::json* tool_config = nullptr;

    // Checked before each tool runs and polled by long-running tools (bash).
    std::function<bool()> is_cancelled;

    // The event-driven counterpart, set per turn by the agent loop. Tools that
    // BLOCK on a condition_variable (the MCP connection layer) wait on this
    // token's cv, so cancellation wakes them instead of relying on a poll
    // slice. Null is legal and means "no cancellation path": call sites and
    // tests that never cancel need not mint one. See cancel_token.hpp.
    CancelTokenPtr cancel_token;

    // The operator's "move to background" (alt+b), for a tool that can hand a
    // running call off to background delivery (Tool::backgroundable). The
    // base is cancel_token's generation snapshotted by ToolExecutor::Execute
    // right before execute(), so only a press landing WHILE this call runs
    // counts. Polled like is_cancelled; the token's cv is also notified.
    std::uint64_t background_base = 0;
    bool BackgroundRequested() const {
        return cancel_token && cancel_token->BackgroundGeneration() != background_base;
    }

    // The operator's limits on how long a call's work runs (settings.json
    // tools.auto_detach_s and tools.max_runtime_s), for a tool that runs
    // processes. Zero = none. auto_detach: after this long in the
    // foreground, a backgroundable call moves its work to the background
    // as BackgroundRequested would -- the model is told it is still
    // running as a task -- instead of holding the turn. A tool whose move
    // is refused (its task limit) clears it and keeps waiting. max_runtime:
    // the most the work may run, foreground and background together; the
    // tool kills it at this, and a model-given deadline may only be
    // shorter. Plain durations, measured by the tool from its own start.
    std::chrono::milliseconds auto_detach{0};
    std::chrono::milliseconds max_runtime{0};

    // Read-only access to the transcript this tool runs inside (session::HistoryWindow,
    // a bound, windowed slice of SessionReader). Set by the agent loop per
    // invocation; null when unavailable -- sessions on stores that are not
    // SQLite-backed (test fakes) have no reader behind the window.
    //
    // WINDOWED ACCESS ONLY, and the type enforces it: a tool reads bounded
    // pages through GetMessages, exactly like the GetMessages RPC, and there
    // is no full-materialization path on the window -- LoadAll exists solely
    // for resume and lives on SessionReader, which no tool holds. Nothing is
    // retained here across calls, so the 512k-1M goal is untouched.
    const session::HistoryWindow* history = nullptr;

    // Incremental output, surfaced as ToolOutputDeltaEvent. Deliberately lossy
    // downstream: the server coalesces and sends only the tail that fits the
    // client's ring buffer, while the authoritative record stays the capped
    // ToolResultBlock. Two artifacts, two jobs.
    std::function<void(std::string_view)> emit_output;

    // --- Deferred-completion surface (background bash; see ARCHITECTURE.md) --
    //
    // Three handles a tool captures when it schedules work that OUTLIVES its
    // own invocation. They are lifetime-safe by construction: the callables'
    // state is the session's shared channels block, which a holder keeps
    // alive, and the weak_ptr is a token the Session alone owns and drops at
    // termination -- so a detached watcher holding them past the session's
    // death degrades (refusal, expired) instead of dangling. Also safe to
    // keep: emit_output (above) and claim_task_result and running_tasks
    // (below), built on the same block. The rest -- is_cancelled, history,
    // prompt_user, path_permitted, resolve_tool_references, tool_config --
    // borrow the Session or the turn and are valid during the call alone.
    // No agent-layer type crosses here.

    // Stages a message for injection at the session's next turn boundary.
    // Empty when the session has no injection channel: a tool whose result
    // would arrive later refuses that mode up front.
    // False means the session is terminating or its queue is full (a bounded
    // count of staged messages), and the message was NOT staged -- log the
    // loss, never retry. The message must be wire-valid where it lands
    // (a user message, or a tool-result keyed to a tool_use the history
    // already carries).
    // A task's result is staged BEFORE its terminal event (emit_task_event,
    // below), never after: the session counts the task live until its end,
    // and from then on reads the queue -- in the other order there is an
    // instant where the task is over and its result nowhere, and the
    // session can read idle in it. A refused (or throwing) push is logged
    // and the end still reported.
    std::function<bool(llm::Message)> schedule_injection;

    // Expires with the session. A long-lived helper polls this (cheaply --
    // expiry is one atomic load on a null-or-live control block) and
    // self-terminates -- for background bash, killpg + reap -- when it does,
    // reporting its task killed (emit_task_event) and injecting no result.
    // This is the ONLY session-death signal such a helper gets, and it is
    // deliberately NOT the turn's CancelToken: CancelTurn must not kill
    // background work, termination must.
    std::weak_ptr<const void> session_lifetime;

    // Task lifecycle events (started/completed/failed/timed out/killed).
    // Optional -- a session may wire none -- and safe to call from any thread.
    // A terminal one goes out after the task's result is staged
    // (schedule_injection, above) -- and goes out all the same when the push
    // was refused or threw, or a killed task stages none.
    std::function<void(const BackgroundTaskEvent&)> emit_task_event;

    // The other end of schedule_injection, for a tool that WAITS on background
    // work inside the turn (the tasks plugin's `wait_tasks`): removes the
    // staged <task-result> notification for `tool_use_id` (the call that
    // started the task) from the session's injection queue and returns its
    // text, so the tool can hand the result to the model inline -- delivered
    // once, and no wake turn for it. nullopt: nothing is staged for that id --
    // not yet (the task still runs; its result is staged before its end is
    // reported), no longer (a turn boundary already delivered it), or never
    // (the push was refused). Safe from any thread; null when the session
    // wires no injection queue.
    std::function<std::optional<std::string>(const std::string& tool_use_id)> claim_task_result;

    // The session's background tasks still running -- every producer's (a
    // bash command, python code, a subagent started without waiting) -- for
    // a tool whose result must not leave work behind it (the node plugin's
    // submit_result). Safe from any thread; null when the session wires no
    // task events.
    std::function<std::vector<RunningBackgroundTask>()> running_tasks;

    // This round runs only calls that end the turn: a bounded turn's last
    // round (Tool::ends_turn). A tool that would refuse its turn-ending call
    // for a reason the model could fix on a later round accepts it here.
    bool final_round = false;

    // --- Plugin prompt (see prompt.hpp; the tool-ask plugin's `ask_user`) ---
    //
    // Blocks until a human answers the plugin-shaped prompt, then returns the
    // outcome and the (unvalidated) answer. Optional -- a session may wire no
    // prompt broker (headless fixtures, tests) -- and null means "host offers
    // no interactive prompt", which a tool treats as PromptOutcome::
    // Unavailable rather than a hang. Not safe to call from a detached
    // thread: it parks on the session's PendingRequests, so it must run where
    // blocking is allowed, exactly like a permission prompt -- the session
    // worker, so a tool that calls it is not parallel_safe(). UNLIKE the
    // deferred-completion handles above it is NOT lifetime-safe: it borrows
    // the Session's own broker, so it may be called only during the
    // invocation it was handed to, never retained for work that outlives it.
    std::function<PromptResult(const PromptRequest&)> prompt_user;

    // Per-FILE permission for a tool that reads files its call never named --
    // grep/glob walking a tree. Permission gating resolves the call's own path
    // (the walk ROOT), so without this an operator's `"**/secrets/**": deny`
    // stopped grep(path="secrets") but not grep(path="."), which read the
    // same files anyway. True = the operator's path rules allow this file
    // under the call's approval: its mode is no stricter than the call's own.
    // A file an `ask` pattern covers is NOT permitted -- a walk cannot prompt
    // per file, so naming the file directly (and being asked) stays the only
    // way in. `absolute` is canonical (the walker never follows symlinks
    // below a canonical root). Set by ToolExecutor::Execute for the duration
    // of execute(); null = no per-path rules apply, everything is permitted.
    std::function<bool(const std::filesystem::path& absolute)> path_permitted;

    // Renders the {tool:<name>} references (tool_references.hpp) in text
    // this call writes for the model -- an acknowledgment, a next-step hint --
    // under the names the model calls those tools by, resolved from THIS
    // tool's plugin like its description. Opt-in per string, never applied
    // to a whole result: a file read or a command's output may contain the
    // syntax as content. Set by ToolExecutor before execute(); null (a test
    // driving execute() directly), references render as their plain names.
    std::function<std::string(std::string_view)> resolve_tool_references;
    std::string ResolveToolReferences(std::string_view text) const {
        return resolve_tool_references ? resolve_tool_references(text)
                                       : PlainToolReferences(text);
    }

    // Per-invocation audit logging (bash logs command, resolved argv or
    // rejection reason, exit code, duration). One process-wide instance for now.
    common::Logger& logger;
};

class Tool {
public:
    virtual ~Tool() = default;

    virtual const ToolSpec& spec() const = 0;
    virtual ToolResult execute(const nlohmann::json& input, ToolContext& ctx) = 0;

    // Declarative opt-in: a tool whose input carries a filesystem path sets this
    // true and implements ExtractPath(). It never calls path_confinement itself
    // for *classification* -- ToolExecutor does that centrally, so the
    // out-of-workdir rule cannot drift between tools. Bash leaves both at their
    // defaults: there is no sound way to know which paths an arbitrary shell
    // command touches without parsing shell semantics.
    virtual bool path_confinement_supported() const { return false; }
    virtual std::optional<std::string> ExtractPath(const nlohmann::json& input) const {
        (void)input;
        return std::nullopt;
    }

    // The string permission PATTERN rules match against (GlobMatch; see
    // ModeRule::patterns). Default: the ExtractPath result
    // for confinement-supported tools -- the executor canonicalizes it before
    // matching. A tool whose subject is not a path overrides this; bash
    // returns the command line (the glob flavor differs accordingly -- the
    // executor knows which subject is a path). nullopt = no subject for this
    // input, so no pattern can match.
    virtual std::optional<std::string> PatternSubject(const nlohmann::json& input) const {
        return path_confinement_supported() ? ExtractPath(input) : std::nullopt;
    }

    // Per-stage subjects for tools whose single subject is a compound of
    // independently-ruleable parts (bash: the pipeline/list stages). Default:
    // none -- the executor then matches PatternSubject alone. Stages ride the
    // SAME glob rules as the whole-line subject; the executor decides how a
    // rule interacts with the set (see permission.hpp PatternSubjects). A
    // wrapper must forward this like every other declarative virtual.
    virtual std::optional<std::vector<std::string>> PatternStages(
        const nlohmann::json& input) const {
        (void)input;
        return std::nullopt;
    }

    // Extra subjects for ask/deny pattern rules ONLY -- alternate spellings of
    // the stages a rule author means by the same program (bash: `/bin/rm x`,
    // `'rm' x`, `sudo rm x` all also present as `rm x`). Never consulted by
    // allow rules, so a tool can only make itself stricter here. Default:
    // none. A wrapper must forward this like PatternStages.
    virtual std::vector<std::string> PatternRestrictSubjects(const nlohmann::json& input) const {
        (void)input;
        return {};
    }

    // Whether allow-mode pattern rules may act on this invocation's stages. A
    // tool whose decomposition can be shaky or can hide a side effect the
    // stages do not name (bash: an unparseable program, a write whose target
    // it cannot place) returns false, which keeps allow rules inert -- ask/deny
    // rules still match, and an allow never outranks a matching ask -- so the
    // rule's default stands. A side effect the tool does name (a redirect to a
    // known file, WritesFiles) leaves it eligible: that write is judged on its
    // own. Default true. A wrapper must forward this like PatternStages.
    virtual bool PatternAllowEligible(const nlohmann::json& input) const {
        (void)input;
        return true;
    }

    // The sibling PATH rule in this tool's spec that judges the files a call
    // writes beyond its own subject (bash: `bash_redirect`, for its output
    // redirects), resolved to a key like any sibling's (ToolRegistry::
    // SiblingKey). Declarative, so the
    // permissions brief can describe it wherever the tool is offered. Empty:
    // the tool writes nothing its subject does not name. A wrapper must
    // forward this like PatternStages.
    virtual std::string_view write_rule() const { return {}; }

    // Those files, for one call (`jq ... > out.json`): each judged by
    // write_rule() and folded most-restrictively over the call's mode,
    // outside-the-project rule included. Empty: nothing else is written
    // this time.
    struct FileWrites {
        // The targets the tool resolved: absolute, or relative to the
        // project root.
        std::vector<std::filesystem::path> paths;
        // The call also writes where the tool cannot say (bash: `> $OUT`,
        // `> ~/x`, a redirect after a `cd`). Judged as a write outside the
        // project to an unknown path, so it is never freer than that --
        // `bash: allow` does not let `> ~/.bashrc` through unasked. The tool
        // keeps PatternAllowEligible false for such a call too (a call whose
        // every write it resolved stays eligible: those writes are judged here).
        bool unresolved = false;
    };
    virtual FileWrites WritesFiles(const nlohmann::json& input, const ToolContext& ctx) const {
        (void)input;
        (void)ctx;
        return {};
    }

    // The sibling PATH rule that judges the files a call READS beyond its
    // own subject (bash: `bash_read`, for the path operands of the programs
    // it knows only read -- `cat f`, `grep x f` -- and its input redirects).
    // Resolved and forwarded like write_rule. Empty: the tool reports no
    // reads.
    virtual std::string_view read_rule() const { return {}; }

    // Those files, for one call: each judged by read_rule() as a write is by
    // write_rule() -- the rule's patterns on the canonical path, its
    // out_of_workdir outside the project (lifted in a read root for a
    // reads-only rule, ToolRegistry::AddReadRoots) -- and folded
    // most-restrictively over the call's mode. The paths the call names,
    // not every file it may reach: a directory a recursive read descends is
    // one path (a walk under it misses hard links, followed symlinks and
    // files created after the check).
    struct FileReads {
        // Absolute, or relative to the project root.
        std::vector<std::filesystem::path> paths;
        // The call also reads where the tool cannot say (`cat $F`, `cat
        // ../*`): refused where the rule's outside-the-project fold denies
        // (it could be any path), otherwise judged by the rule's own mode --
        // an outside ask is about the places a call names, and asking about
        // every computed path would stall everyday commands.
        bool unresolved = false;
    };
    virtual FileReads ReadsFiles(const nlohmann::json& input, const ToolContext& ctx) const {
        (void)input;
        (void)ctx;
        return {};
    }

    // Declarative opt-in for per-preset plugin config: the namespace this tool
    // reads from the active preset's `tool_config` frontmatter map
    // (agents/*.md: `tool_config: {<namespace>: {...}}`). Delivered
    // per-invocation as ToolContext::tool_config -- THIS tool's slice only, or
    // null when the preset declares none. Default empty: a tool that reads no
    // per-preset config never sees anyone's slice. Two plugins claiming the
    // same namespace is a FATAL startup collision (the name resolution discipline,
    // one level up); several tools of ONE plugin sharing a namespace is normal.
    // See ARCHITECTURE.md "Server plugins" and docs/PLUGINS.md for the author
    // contract (the plugin owns its slice's schema and its merge with its own
    // plugins.json config).
    virtual std::string_view config_namespace() const { return {}; }

    // Declarative opt-OUT from parallel dispatch (see ARCHITECTURE.md "Tool
    // dispatch"): a tool whose execute() cannot safely overlap another
    // execution of the same tool in this session sets this false. The agent
    // loop then runs its invocations one at a time on the session worker, in
    // assistant-block order, while parallel-safe calls of the same round run on
    // the pool. Default true: a tool that holds no per-session mutable state is
    // safe by construction (ToolContext is per-invocation; providers are
    // stateless by contract).
    //
    // bash opts out: its per-session cwd/env map (owned by the tools-bash
    // plugin, adopted wholesale after each command) would race a concurrent
    // invocation's adopt step. That is a data race the plugin can see, not a
    // semantic ambiguity -- flipping this to true is safe once the plugin
    // serializes adoption internally.
    virtual bool parallel_safe() const { return true; }

    // True = a running call honours ToolContext::BackgroundRequested: it
    // stops waiting, keeps the work alive as a background task whose result
    // is injected later, and returns an acknowledgment now (bash hands its
    // live process to a watcher; python_exec demotes its wait). Rides the
    // started event so a client offers alt+b only where it does something.
    virtual bool backgroundable() const { return false; }

    // True = a successful call may finish the turn (ToolResult::turn_result
    // or turn_failure; the node plugin's submit_result and report_failure).
    // When a tool_choice required/final preset's bounded turn reaches its
    // last round and at least one offered tool says so, that round runs only
    // calls to such tools, and its fallback request offers only them
    // (agent_loop.cpp): a tool that sets either field must declare it here,
    // or its call is refused there.
    virtual bool ends_turn() const { return false; }

    // Per-invocation permission NARROWING for tools whose danger depends on the
    // ARGUMENTS rather than the tool (the skill tool: which skill body it is
    // about to hand the model). Folded into ResolveMode as most_restrictive --
    // it can only tighten, never widen -- and folded BEFORE the run mode so
    // Bypass still washes an Ask back to allow and AllowOnly still clamps it to
    // deny. Default: no narrowing.
    virtual std::optional<PermissionMode> mode_override_for(const nlohmann::json& input,
                                                            const ToolContext& ctx) const {
        (void)input;
        (void)ctx;
        return std::nullopt;
    }

    // What an `Ask` prompt should show, and which session grants it may offer.
    // Takes the context because the answer is session-dependent: bash resolves
    // argv[0] against the session's PATH, so `git` may be /usr/bin/git in one
    // session and /tmp/git in another -- and showing the resolved path is the
    // whole point (see GrantOffer).
    //
    // The default -- name only, no grants -- reproduces today's behaviour: every
    // Ask prompts, nothing is ever remembered. A tool opts in by overriding.
    virtual PermissionDisclosure Disclose(const nlohmann::json& input,
                                          const ToolContext& ctx) const {
        (void)input;
        (void)ctx;
        return PermissionDisclosure{spec().name, {}, true};
    }

    // One line describing THIS call for a client's live tool row ("$ make
    // test"), carried on the wire as ToolExecutionEvent.summary. Cheap and
    // pure: it runs on every call. Empty (the default): the client summarizes
    // the input itself.
    virtual std::string Summary(const nlohmann::json& input) const {
        (void)input;
        return {};
    }
};

}  // namespace minimal::tools

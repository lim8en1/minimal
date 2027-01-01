#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/tools/grant_set.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_checker.hpp"
#include "minimal/tools/permission_inspector.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace minimal::tools {

// The output of the gating phase, and everything Execute needs. Owns the
// resolved tool's shared_ptr (the registry hands out copies precisely so an
// in-flight invocation survives a concurrent MCP replacement) and, when the
// gate refused the call, the error result that answers it. A denial is a VALUE
// rather than an error state so Execute stays total: it returns the block it
// was given and touches nothing else.
struct PreparedInvocation {
    std::string tool_use_id;
    std::string tool_name;
    nlohmann::json input;
    // May be null on any denial (an unknown tool, a gate that threw, a
    // denial the caller made before gating); a known tool's gate denial
    // keeps it. Whether the call runs is `denial`'s to say, never this.
    std::shared_ptr<Tool> tool;
    std::optional<llm::ToolResultBlock> denial;
    // The operator denied this call AND asked to end the turn ("deny and
    // stop"). Only ever set alongside `denial`; the agent loop honors it after
    // the round's gating -- no further call of the round runs, and no provider
    // call follows.
    bool stop_turn = false;

    // The confinement verdict Prepare's out-of-workdir fold used, carried so
    // Execute can re-check it (TOCTOU: the two phases are separated by the rest
    // of the round's gating, including Ask prompts that can sit for minutes).
    // checked=false when the fold never ran -- tool not path-bearing or no
    // path extractable. A denied call may carry it too; Execute never reads
    // it then.
    bool path_confinement_checked = false;
    bool was_inside_project_root = false;
    // Where the path resolved then (PermissionVerdict::confined_path).
    std::filesystem::path approved_path;

    // ToolContext::path_permitted for this call, built in Prepare on the
    // session worker from a SNAPSHOT of the policies (Execute may run on a
    // pool thread and must not read executor state). Null when no pattern
    // rule could tell one file from another for this tool.
    std::function<bool(const std::filesystem::path&)> path_permitted;
};

// The single call site the agent loop uses for tool invocation. Permission
// gating lives entirely here: Tool::execute() implementations never reference
// PermissionChecker, so the safety model cannot vary per tool.
//
// THREAD CONTRACT (parallel dispatch -- see ARCHITECTURE.md "Tool dispatch"):
//
//   Prepare   -- SESSION WORKER ONLY. Reads and adds to the unit's grants
//                (GrantSet: locked, as every session of the unit gates on
//                its own worker) and BLOCKS on the permission checker, which must
//                never happen on a pool thread: teardown wakes permission
//                waiters via PendingRequests::Shutdown, a mechanism keyed to
//                the worker, and a grant an earlier call acquires must be
//                visible to later calls in the same round, which is exactly
//                the sequential ordering this phase runs in.
//   Execute   -- any thread. Touches no executor state; the tool's shared_ptr
//                rides in the PreparedInvocation.
//
// Run() composes the two on the calling thread and is the whole contract for
// callers that dispatch sequentially (width 1, serial-only tools, tests).
class ToolExecutor : public PermissionInspector {
public:
    // `policy` holds the spec rules (permission_spec.hpp) resolved for this
    // session's preset; `models` the plugin permission models bound to it
    // (permission_model.hpp). A child session has no other: its role is its
    // own preset's, never its parent's (ARCHITECTURE.md "Subagents").
    // `grants` is the set its unit's sessions share (SessionRegistry::
    // GrantsForUnit); null gives the executor a set of its own -- a unit of
    // one, as for a session built outside the registry.
    ToolExecutor(ToolRegistry& registry, PermissionChecker& checker, PermissionPolicy policy,
                 PermissionModels models, PermissionRunMode run_mode,
                 const hooks::HookDispatcher* hooks = nullptr,
                 std::shared_ptr<GrantSet> grants = nullptr);

    // NEVER THROWS. A tool_use the loop has already persisted must be answered
    // on every path, or history keeps an orphaned call that both wire formats
    // reject on the next request -- one throwing tool would poison the session
    // for good. Plugin code (Disclose, execute) reading input the
    // MODEL wrote is where the throws come from; see the comment on Run().
    //
    // GATE-THEN-RUN. Prepare resolves the permission decision for one call --
    // resolve every call of a round first, THEN execute them: prompts still
    // arrive one at a time (better UX than five simultaneous modals), a grant
    // granted mid-round satisfies later calls, and no pool thread can park in
    // the checker. Run() is Prepare+Execute and is all a sequential caller needs.
    [[nodiscard]] PreparedInvocation Prepare(const std::string& tool_use_id,
                                             const std::string& tool_name,
                                             const nlohmann::json& input, ToolContext& ctx);

    // Runs a prepared call. Thread-safe: reads nothing mutable on *this. The
    // ctx passed here belongs to THIS invocation (parallel callers each hold
    // their own) and must be the one Prepare was given: Prepare set its
    // tool_use_id and resolve_tool_references, which Execute does not repeat.
    // NEVER THROWS, for the same history-integrity reason as Run.
    // `turn_result` / `turn_failure`, when given, receive a successful
    // result's ToolResult::turn_result / turn_failure (left untouched
    // otherwise): the block is what the model reads, the turn's end is what
    // the loop acts on.
    [[nodiscard]] llm::ToolResultBlock Execute(const PreparedInvocation& prepared,
                                               ToolContext& ctx,
                                               std::optional<nlohmann::json>* turn_result = nullptr,
                                               std::optional<std::string>* turn_failure = nullptr);

    // Sequential convenience: gate and run on the calling thread.
    llm::ToolResultBlock Run(const std::string& tool_use_id, const std::string& tool_name,
                              const nlohmann::json& input, ToolContext& ctx);

    // The gate's whole verdict for one invocation: the final mode and the rule
    // that decided it, in the words a denial and a prompt show the operator
    // ("preset: file_write=deny", "pattern `git push *`=ask", "outside the
    // project: out_of_workdir=ask", "run mode allow-only turns ask into
    // deny"), and for an ask every step that resolved to it (ask_causes).
    // Pure: no prompt, no hook, no grant --
    // which is also what makes it the /permissions dry run.
    using Verdict = PermissionVerdict;   // the SDK's name (permission_inspector.hpp)
    Verdict Explain(const Tool& tool, const nlohmann::json& input, const ToolContext& ctx) const;

    // Explain by tool name, for the /permissions dry run: nullopt when no such
    // tool is registered. `grants_satisfy` (optional) reports whether the
    // grants held right now would answer a resulting Ask without a prompt --
    // the same test Prepare runs (disclosure conjunction + ask_grantable).
    // SESSION WORKER ONLY, like Prepare (the unit's grant set it reads is
    // locked: another session of the unit may add to it meanwhile).
    std::optional<Verdict> Explain(const std::string& tool_name, const nlohmann::json& input,
                                   const ToolContext& ctx, bool* grants_satisfy = nullptr,
                                   const config::PresetStates* preset_states = nullptr) const override;

    // --- Non-tool subjects ----------------------------------------------------
    //
    // A plugin's request to gate something that is not a tool call (an inbound
    // signal, a resource read). `owner` is the submitting plugin: only ITS
    // permission model is consulted (ResolveSubject), and a model answering
    // nullopt leaves `default_mode`. Around that, the same pipeline a tool call
    // gets: the run mode, the unit's grants (key "<owner>:<kind>:<key>"), the
    // permission_prompted hook, and the human prompt. Fail-closed: a model
    // that throws denies. SESSION WORKER ONLY, like Prepare.
    using SubjectCheck = tools::SubjectCheck;      // permission_inspector.hpp
    using SubjectVerdict = tools::SubjectVerdict;
    SubjectVerdict CheckSubject(const SubjectCheck& check, ToolContext& ctx);

    // Exposed for testing and for surfacing "what would happen" without running.
    PermissionMode ResolveMode(const Tool& tool, const nlohmann::json& input,
                                const ToolContext& ctx) const {
        return Explain(tool, input, ctx).mode;
    }

    // True when every key this invocation discloses has already been granted, so
    // the prompt can be skipped. Exposed for testing the invariants directly.
    bool SatisfiedByGrants(const PermissionDisclosure& disclosure) const;

    std::size_t granted_count() const { return grants_->size(); }

    // shift+tab's run-mode switch (SetRunModeEvent), applied by
    // Session::SetRunMode on the READER thread the moment the event arrives
    // -- the mode must be able to land mid-turn, at the very next gated tool
    // call, and a queued work item would wait out the whole turn for nothing.
    // The write is as safe cross-thread as the reads it serves: this is a
    // single atomic enum with no dependent data, and every reader (tool
    // dispatch, a child session's start, metadata emission) already loads it
    // lock-free. `relaxed` is deliberate -- the value has no ordering
    // relationship with any other write.
    void SetRunMode(PermissionRunMode mode) {
        run_mode_.store(mode, std::memory_order_relaxed);
    }

    // A preset switch (/agent, /model re-resolution, a per-turn borrow and its
    // restore) is a POLICY swap: without this the executor kept enforcing the
    // policy of whichever preset the session was CREATED with, so `/agent plan`
    // from build still asked for writes plan denies. SESSION WORKER ONLY, at a
    // turn boundary or turn pop -- the same thread and ordering Prepare runs on,
    // so no lock is needed. Grants and the run mode are untouched.
    void SetPolicies(PermissionPolicy policy, PermissionModels models) {
        policy_ = std::move(policy);
        policy_snapshot_.reset();  // rebuilt on next use; see PathPermittedFor
        models_ = std::move(models);
    }

    // The labels every tool hook payload carries (core.pre_tool_use,
    // core.permission_prompted, core.post_tool_use) -- one source, so a
    // `permission_key`/`plugin` hook filter means the same thing at every
    // point. `plugin` is the tool's owning plugin ("" for core's own tools;
    // the namespace owner, "mcp", for group tools). Thread-safe: reads the
    // registry under its own lock.
    struct HookLabels {
        std::string permission_key;
        std::string plugin;
    };
    HookLabels hook_labels(const std::string& tool_name, const nlohmann::json& input) const;

    // The grants held, for /permissions: the unit's, which every session of
    // it shares. Sorted for deterministic tests.
    std::vector<std::string> granted_keys() const override { return grants_->Keys(); }

    // /permissions revoke: drops one held grant (true if it was held), or all
    // of them -- for every session of the unit, as the grant was.
    bool RevokeGrant(const std::string& key) override { return grants_->Revoke(key); }
    std::size_t RevokeAllGrants() override { return grants_->RevokeAll(); }

    // The run mode now -- a per-turn borrow's narrowed one while it runs: what
    // a child session started from here inherits (the user's stance), and
    // what the client's {permission_mode} status segment reflects.
    PermissionRunMode run_mode() const override { return run_mode_.load(std::memory_order_relaxed); }

    // The rules this session runs under (its preset's), for /permissions.
    const PermissionPolicy& policy() const override { return policy_; }
    const PermissionModels& permission_models() const override { return models_; }


private:
    // The bound model governing `permission_key`, or null. A tool inside a
    // reserved namespace may only be governed by the namespace owner's model:
    // another plugin's model claiming it is ignored.
    const BoundPermissionModel* ClaimantFor(const PermissionModels& models,
                                            std::string_view permission_key) const;

    // The real body of the gating phase, split out only so Prepare() can be the
    // one place the catch lives -- an inline try around a function this long
    // invites a later edit to slip a return past it.
    PreparedInvocation PrepareGuarded(const std::string& tool_use_id,
                                      const std::string& tool_name, const nlohmann::json& input,
                                      ToolContext& ctx);

    // The human's answer to `request`, for an ask the unit's grants answer
    // once `covered` holds (null: none can). While it waits, a grant another
    // session of the unit mints that makes `covered` true answers it as an
    // allow that grants nothing, and its prompt leaves every client: exactly
    // what asking anew would do -- the same test, none under allow-only --
    // so it is never broader than the grant. SESSION WORKER ONLY, like
    // Prepare.
    PermissionResponse AskHuman(const PermissionRequest& request,
                                const std::function<bool()>& covered);

    // The per-file permission predicate for an allowed call (see
    // ToolContext::path_permitted), or null when it could not exclude
    // anything: not a path tool, a plugin model owns the base stage, or
    // the policy carries no pattern rules for the tool.
    std::function<bool(const std::filesystem::path&)> PathPermittedFor(
        const Tool& tool, const nlohmann::json& input, const ToolContext& ctx) const;


    ToolRegistry& registry_;
    PermissionChecker& checker_;
    PermissionPolicy policy_;
    // An immutable shared copy of policy_ for the per-file
    // permission predicate (it outlives the call, possibly on a pool thread).
    // Built lazily and shared by every call until the policy changes -- the
    // predicate used to deep-copy the whole policy (nested maps of vectors) per
    // path-tool call. Worker-thread state, like policy_ itself.
    mutable std::shared_ptr<const PermissionPolicy> policy_snapshot_;
    PermissionModels models_;
    std::atomic<PermissionRunMode> run_mode_;  // atomic: see SetRunMode's comment

    // The unit's grants (grant_set.hpp): in memory, deliberately -- never
    // written to config or to the session store. A grant's value is a human
    // judging a specific disclosed invocation at that moment; persisting it
    // keeps the shape and discards the substance, which is how a consent
    // affordance decays into an allowlist. Never null.
    std::shared_ptr<GrantSet> grants_;

    // The process-wide hook dispatcher (track O). Borrowed, null in tests that
    // exercise only the permission chain: both emissions below are no-ops then.
    // Two points are emitted from here:
    //   core.pre_tool_use      -- SYNC and VETO-CAPABLE, placed after the
    //                             AlwaysDeny short-circuit (a hook never sees a
    //                             call policy already denied -- hooks only
    //                             narrow) and before grants/Ask (a hook deny
    //                             suppresses the prompt).
    //   core.permission_prompted -- observe-only, fired when an Ask is about
    //                             to round-trip to a human.
    const hooks::HookDispatcher* hooks_ = nullptr;
};

}  // namespace minimal::tools

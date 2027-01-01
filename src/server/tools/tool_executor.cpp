#include "minimal/tools/tool_executor.hpp"

#include "minimal/tools/arguments.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "minimal/tools/path_confinement.hpp"
#include "minimal/tools/pattern_match.hpp"
#include "minimal/tools/permission_model_util.hpp"

namespace minimal::tools {
namespace {

llm::ToolResultBlock ErrorResult(const std::string& tool_use_id, std::string text) {
    llm::ToolResultBlock block;
    block.tool_use_id = tool_use_id;
    block.is_error = true;
    block.content.push_back(llm::TextBlock{std::move(text)});
    return block;
}

}  // namespace

ToolExecutor::ToolExecutor(ToolRegistry& registry, PermissionChecker& checker,
                            PermissionPolicy policy, PermissionModels models,
                            PermissionRunMode run_mode,
                            const hooks::HookDispatcher* hooks,
                            std::shared_ptr<GrantSet> grants)
    : registry_(registry),
      checker_(checker),
      policy_(std::move(policy)),
      models_(std::move(models)),
      run_mode_(run_mode),
      grants_(grants != nullptr ? std::move(grants) : std::make_shared<GrantSet>()),
      hooks_(hooks) {}

const BoundPermissionModel* ToolExecutor::ClaimantFor(const PermissionModels& models,
                                                      std::string_view permission_key) const {
    const BoundPermissionModel* claimant = FindClaimant(models, permission_key);
    if (claimant == nullptr) return nullptr;
    // A namespace a PLUGIN reserved is governed by that plugin's model only.
    // (A core-reserved namespace -- the test harness -- names no model.)
    const auto owner = registry_.ReservedOwnerOf(permission_key);
    return owner && !owner->empty() && *owner != claimant->name ? nullptr : claimant;
}

namespace {

// What the model reads for a call whose permission check itself failed: the
// operator's text names the plugin and its exception, neither of which the
// model can act on.
constexpr const char* kModelCheckFailed = "the permission check for this call failed";

// A mode outside the enum (a config integer cast unchecked) matches none of
// the Deny/Ask tests downstream and would run the call unprompted: answered
// as a throw is -- Deny, naming the model.
bool IsKnownMode(PermissionMode mode) {
    return mode == PermissionMode::AlwaysDeny || mode == PermissionMode::Ask ||
           mode == PermissionMode::AlwaysAllow;
}

std::string UnknownModeWhy(const BoundPermissionModel& bound, PermissionMode mode) {
    return "permission model '" + bound.name + "' answered an unknown mode (" +
           std::to_string(static_cast<int>(mode)) + ")";
}

// One plugin permission model's answer. Fail-closed: a model that throws
// answers Deny, naming itself -- plugin code is not trusted to return
// normally, like every other entry point. A model that leaves `model_why`
// empty gets the bare "a rule decided" in the model's words.
PermissionAnswer ResolveModel(const BoundPermissionModel& bound, const Tool& tool,
                              std::string_view permission_key, const nlohmann::json& input,
                              const ToolContext& ctx, const void* layer) {
    try {
        PermissionAnswer answer =
            bound.model->Resolve(PermissionQuery{tool, permission_key, input, ctx, layer});
        if (!IsKnownMode(answer.mode)) {
            return {PermissionMode::AlwaysDeny, UnknownModeWhy(bound, answer.mode),
                    kModelCheckFailed};
        }
        if (answer.model_why.empty()) {
            answer.model_why = model_rule_text("this call", answer.mode);
        }
        return answer;
    } catch (const std::exception& e) {
        return {PermissionMode::AlwaysDeny,
                "permission model '" + bound.name + "' failed: " + e.what(), kModelCheckFailed};
    } catch (...) {
        return {PermissionMode::AlwaysDeny, "permission model '" + bound.name + "' failed",
                kModelCheckFailed};
    }
}

// The project root as confine() resolves it, which every cause's path is
// resolved against: a symlinked root (/tmp on macOS) compares to them.
std::filesystem::path CanonicalRoot(const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(root, ec);
    return ec ? root : canonical;
}

// The binding of a model by its plugin's name.
const BoundPermissionModel* FindByName(const PermissionModels& models, std::string_view name) {
    for (const auto& bound : models) {
        if (bound.name == name) return &bound;
    }
    return nullptr;
}

}  // namespace

ToolExecutor::Verdict ToolExecutor::Explain(const Tool& tool, const nlohmann::json& input,
                                           const ToolContext& ctx) const {
    // 1. Whose rules govern this call. The PERMISSION key (the non-alias
    //    name), never the surface name: a rule keeps governing a tool when an
    //    alias changes what the model sees.
    const std::string_view permission_key = registry_.PermissionKeyFor(tool.spec().name);
    const std::string rule_key(permission_key);
    // A plugin permission model claiming the tool answers for it outright;
    // every other tool resolves from the spec rules in the policy.
    const BoundPermissionModel* claimant = ClaimantFor(models_, permission_key);

    // Path confinement, canonicalized at most ONCE: the pattern subject and
    // the outside-the-project fold use the identical canonical path.
    std::optional<std::string> confinable_path;
    std::optional<ConfineResult> confined;
    if (tool.path_confinement_supported()) {
        confinable_path = tool.ExtractPath(input);
        if (confinable_path) {
            confined = confine(ctx.project_root, *confinable_path, /*must_exist=*/false);
        }
    }

    // The pattern subject is computed only when the policy carries pattern
    // rules for this tool. A canonical path anchors patterns like
    // "**/.env" at "/" for confinement tools; the raw subject stands for
    // everything else (bash's command line).
    PatternSubjects subjects;
    bool subject_is_path = false;
    if (claimant == nullptr &&
        policy_.has_patterns(rule_key)) {
        if (tool.path_confinement_supported()) {
            if (confinable_path) {
                subjects.whole =
                    confined->ok ? confined->absolute_path.string() : *confinable_path;
                subject_is_path = true;
            }
        } else if (auto raw = tool.PatternSubject(input)) {
            subjects.whole = std::move(*raw);
        }
        subjects.stages = tool.PatternStages(input).value_or(std::vector<std::string>{});
        subjects.allow_eligible = tool.PatternAllowEligible(input);
        subjects.restrict_only = tool.PatternRestrictSubjects(input);
    }

    // `why` names the rule behind `mode`; every fold below that TIGHTENS the
    // mode replaces it, so it always explains the final answer. `why.text` is
    // the operator's and may name where a rule is written; `why.model` says
    // the same without it, for the model's denial.
    PermissionReason why;
    PermissionMode mode = PermissionMode::AlwaysDeny;
    // Every step below that resolves to ask adds its cause, whether or not it
    // is the one `why` ends up naming: a call asked about both for its
    // command and for a file it writes is asked about both.
    std::vector<AskCause> causes;
    const auto note_ask = [&causes](PermissionMode step, AskCause cause) {
        if (step == PermissionMode::Ask) causes.push_back(std::move(cause));
    };
    if (claimant != nullptr) {
        PermissionAnswer answer =
            ResolveModel(*claimant, tool, permission_key, input, ctx, claimant->layer.get());
        mode = answer.mode;
        why = {std::move(answer.why), std::move(answer.model_why)};
        note_ask(mode, {.kind = AskCause::Kind::Model});
    } else if (registry_.IsReserved(permission_key)) {
        // A dynamic tool in a reserved namespace that no model governs (its
        // plugin registered none, or none is bound to this preset). Fail
        // closed to a human.
        mode = PermissionMode::Ask;
        why = {"no permission model governs " + std::string(permission_key),
               "no rule covers this call"};
        note_ask(mode, {.kind = AskCause::Kind::Rule});
    } else {
        mode = policy_.mode_for(rule_key, subjects, subject_is_path, &why);
        note_ask(mode, {.kind = AskCause::Kind::Rule, .unallowed_stages = why.unallowed_stages});
    }
    auto tighten = [&](PermissionMode candidate, auto&& describe) {
        if (candidate < mode) {
            mode = candidate;
            why = describe();
        }
    };

    // 2. Outside the project: a path that resolves outside the root (or not
    //    at all -- fail closed) folds the tool's out_of_workdir rule in. A
    //    FOLD, never a substitution: a write deny plus `out_of_workdir: allow`
    //    must not permit /etc/foo while denying ./foo.cpp.
    bool checked = false;
    bool inside = false;
    std::optional<std::filesystem::path> outside_path;
    bool outside = false;
    if (tool.path_confinement_supported() && confinable_path) {
        checked = true;
        inside = confined->ok && !confined->outside_project_root;
        if (!inside) {
            outside = true;
            if (confined->ok) outside_path = confined->absolute_path;
        }
    }
    // The read roots plugins contribute, asked for at most once per call and
    // only for a path outside the project a reads-only rule judges.
    std::optional<std::vector<std::filesystem::path>> read_roots;
    const auto in_read_root = [&](const PermissionPolicy& policy, std::string_view key,
                                  const std::optional<std::filesystem::path>& absolute) {
        if (!absolute || !policy.reads_only(key)) return false;
        if (!read_roots) read_roots = registry_.ReadRootsFor(ctx.project_root);
        return InReadRoot(*absolute, *read_roots);
    };
    if (mode != PermissionMode::AlwaysDeny && outside && claimant == nullptr) {
        PermissionReason outside_why;
        const PermissionMode folded = policy_.outside_mode_for(
            rule_key, outside_path, &outside_why, in_read_root(policy_, rule_key, outside_path));
        note_ask(folded, {.kind = policy_.reads_only(rule_key) ? AskCause::Kind::OutsideRead
                                                               : AskCause::Kind::OutsideWrite,
                          .path = outside_path});
        tighten(folded, [&] {
            return PermissionReason{"outside the project: " + outside_why.text,
                                    "outside the project: " + outside_why.model};
        });
    }

    // 3b. Files the call writes or reads beyond its own subject (bash's
    //     output redirects, and the path operands of the programs it knows
    //     only read): each is judged by the tool's sibling path rule for that
    //     direction, outside-the-project fold included, folded like
    //     everything above. A file access that is not allowed outright is not
    //     a binary's to wave through either: a grant on `jq` vouches for
    //     running jq, never for where its output lands or which file it is
    //     handed.
    //     A write the tool cannot place (`> ~/.bashrc`, `> $OUT`) could be
    //     anywhere: it is judged as one outside the project of an unknown
    //     path, so it is never freer than that, however freely the tool runs.
    //     A read it cannot place (`cat "$F"`, a loop over a glob) binds the
    //     outside rule only where that rule denies: a deny there means
    //     nothing outside is read, while an ask is about the places a call
    //     names -- asking about every computed path would stall everyday
    //     commands, and the rule could not say where the read goes anyway.
    bool files_restrict = false;
    const auto judge_files = [&](std::string_view rule, std::string_view verb, bool reading,
                                 const std::vector<std::filesystem::path>& paths,
                                 bool unresolved) {
        if (paths.empty() && !unresolved) return;
        const std::string key = registry_.SiblingKey(permission_key, rule);
        const auto judge = [&](const PermissionPolicy& policy, std::string_view who) {
            // One file: its path when resolved, nullopt when not.
            const auto judge_one = [&](const std::optional<std::filesystem::path>& target) {
                const ConfineResult where =
                    target ? confine(ctx.project_root, target->string(), /*must_exist=*/false)
                           : ConfineResult{};
                PatternSubjects path_subject;
                if (target) {
                    path_subject.whole =
                        where.ok ? where.absolute_path.string() : target->string();
                }
                PermissionReason file_why;
                PermissionMode target_mode =
                    policy.mode_for(key, path_subject, /*subject_is_path=*/true, &file_why);
                if (!where.ok || where.outside_project_root) {
                    PermissionReason outside_why;
                    const std::optional<std::filesystem::path> absolute =
                        where.ok ? std::optional(where.absolute_path) : std::nullopt;
                    const PermissionMode folded =
                        policy.outside_mode_for(key, absolute, &outside_why,
                                                reading && in_read_root(policy, key, absolute));
                    const bool binds =
                        target || !reading || folded == PermissionMode::AlwaysDeny;
                    if (binds && folded < target_mode) {
                        target_mode = folded;
                        file_why = {"outside the project: " + outside_why.text,
                                    "outside the project: " + outside_why.model};
                    }
                }
                if (target_mode != PermissionMode::AlwaysAllow) files_restrict = true;
                note_ask(target_mode,
                         {.kind = reading ? AskCause::Kind::FileRead : AskCause::Kind::FileWrite,
                          .path = target && where.ok ? std::optional(where.absolute_path)
                                                     : std::nullopt});
                tighten(target_mode, [&] {
                    const std::string what =
                        std::string(who) + std::string(verb) +
                        (target ? " `" + target->string() + "`"
                                : std::string(" a file whose path the command computes")) +
                        ": ";
                    return PermissionReason{what + file_why.text, what + file_why.model};
                });
            };
            for (const auto& target : paths) judge_one(target);
            if (unresolved) judge_one(std::nullopt);
        };
        judge(policy_, "");
    };
    if (mode != PermissionMode::AlwaysDeny && claimant == nullptr && !tool.write_rule().empty()) {
        const auto writes = tool.WritesFiles(input, ctx);
        judge_files(tool.write_rule(), "writes", /*reading=*/false, writes.paths,
                    writes.unresolved);
    }
    if (mode != PermissionMode::AlwaysDeny && claimant == nullptr && !tool.read_rule().empty()) {
        const auto reads = tool.ReadsFiles(input, ctx);
        judge_files(tool.read_rule(), "reads", /*reading=*/true, reads.paths, reads.unresolved);
    }

    // 4. The tool's own per-invocation narrowing (the skill tool marks ask-mode
    //    skills): the same most_restrictive fold, and deliberately BEFORE the
    //    run mode -- Bypass washes the narrowed Ask back to allow and
    //    AllowOnly clamps it to deny, exactly like any other Ask. A tool can
    //    tighten its own call, never widen one.
    if (mode != PermissionMode::AlwaysDeny) {
        if (auto narrowed = tool.mode_override_for(input, ctx)) {
            note_ask(*narrowed, {.kind = AskCause::Kind::Tool});
            tighten(*narrowed, [&] {
                // The model's words carry no config vocabulary ("ask").
                return PermissionReason{
                    "the tool requires " + std::string(mode_name(*narrowed)) + " for this input",
                    *narrowed == PermissionMode::AlwaysDeny
                        ? "the tool refuses this input"
                        : "the tool needs the user's approval for this input"};
            });
        }
    }

    // An Ask an `ask` PATTERN produced is a demand to be asked about this
    // invocation: grants must not satisfy it (grants are blanket per
    // binary; the pattern is not). The outside rule's ask patterns too, for
    // a path outside the project.
    const auto ask_pattern = [&](const PermissionPolicy& policy) {
        return policy.ask_pattern_matches(rule_key, subjects, subject_is_path) ||
               (outside && policy.outside_ask_pattern_matches(
                               rule_key, outside_path, in_read_root(policy, rule_key, outside_path)));
    };
    Verdict verdict;
    verdict.ask_grantable =
        claimant != nullptr ||
        (!files_restrict && !ask_pattern(policy_));
    verdict.confinement_checked = checked;
    verdict.inside_project_root = checked && inside;
    if (checked && confined->ok) verdict.confined_path = confined->absolute_path;

    // 5. Run mode wraps whatever the rules decided.
    const PermissionRunMode run_mode = run_mode_.load(std::memory_order_relaxed);
    verdict.mode = apply_run_mode(mode, run_mode);
    if (verdict.mode != mode) {
        if (run_mode == PermissionRunMode::AllowOnly) {
            why = {"run mode allow-only turns ask into deny (would ask: " + why.text + ")",
                   "no one can approve a call in this session, so a call that needs approval "
                   "is denied (" + why.model + ")"};
        } else {
            why = {"run mode bypass approves prompts (would ask: " + why.text + ")",
                   "calls that need approval are approved in this session (" + why.model +
                       ")"};
        }
    }
    verdict.reason = std::move(why.text);
    verdict.model_reason = std::move(why.model);
    if (verdict.mode == PermissionMode::Ask) verdict.ask_causes = std::move(causes);
    return verdict;
}

llm::ToolResultBlock ToolExecutor::Run(const std::string& tool_use_id,
                                        const std::string& tool_name,
                                        const nlohmann::json& input, ToolContext& ctx) {
    PreparedInvocation prepared = Prepare(tool_use_id, tool_name, input, ctx);
    return Execute(prepared, ctx);
}

PreparedInvocation ToolExecutor::Prepare(const std::string& tool_use_id,
                                         const std::string& tool_name,
                                         const nlohmann::json& input, ToolContext& ctx) {
    // EVERY EXIT PATH ANSWERS THE CALL, including a throw, and that is a
    // history-integrity requirement rather than politeness. The agent loop
    // persists the assistant message carrying the tool_use BEFORE running any
    // tool and appends the results AFTER all of them, so an exception escaping
    // here leaves an orphaned tool_use in history -- the exact state
    // snap_compaction_boundary exists to prevent, and a hard 400 on both wire
    // formats. The session survives the throw (Session::RunOneTurn catches it)
    // and then fails every subsequent turn forever.
    //
    // A throw is expected here, not exceptional: everything below Find() is
    // plugin code -- Disclose and execute are all arbitrary native
    // code by design -- reading a JSON input the MODEL wrote. `{"offset": "1"}`
    // is a type_error out of nlohmann, and the model has no schema obligation it
    // can be held to. Every other plugin entry point in the tree is already
    // wrapped this way (observers, commands); this was the one that wasn't.
    try {
        return PrepareGuarded(tool_use_id, tool_name, input, ctx);
    } catch (const std::exception& error) {
        ctx.logger.warn("tool '{}' threw while gating: {}", tool_name, error.what());
        PreparedInvocation failed;
        failed.tool_use_id = tool_use_id;
        failed.tool_name = tool_name;
        failed.input = input;
        failed.denial = ErrorResult(tool_use_id,
                                    "tool '" + tool_name + "' failed: " + error.what());
        return failed;
    } catch (...) {
        ctx.logger.warn("tool '{}' threw a non-standard exception while gating", tool_name);
        PreparedInvocation failed;
        failed.tool_use_id = tool_use_id;
        failed.tool_name = tool_name;
        failed.input = input;
        failed.denial = ErrorResult(
            tool_use_id, "tool '" + tool_name + "' failed with an unrecognized exception");
        return failed;
    }
}

PreparedInvocation ToolExecutor::PrepareGuarded(const std::string& tool_use_id,
                                                const std::string& tool_name,
                                                const nlohmann::json& input, ToolContext& ctx) {
    PreparedInvocation prepared;
    prepared.tool_use_id = tool_use_id;
    prepared.tool_name = tool_name;
    prepared.input = input;

    // The shared_ptr copy is the lifetime guarantee: it outlives this call
    // even if a concurrent MCP replacement removes the tool from the registry
    // mid-invocation (the permission Ask below can block for minutes).
    std::shared_ptr<Tool> tool = registry_.Find(tool_name);
    if (tool == nullptr) {
        prepared.denial = ErrorResult(tool_use_id, "unknown tool: " + tool_name);
        return prepared;
    }
    prepared.tool = tool;

    // The invocation id belongs to the context before anything runs: a tool
    // that ties follow-up work to its own call (subagent completion injection)
    // reads it from there.
    ctx.tool_use_id = tool_use_id;
    // References in the call's own text resolve like its description: from
    // the name the model called, whose plugin an unqualified name prefers.
    // Bound to the registry the executor itself borrows.
    ctx.resolve_tool_references = [registry = &registry_,
                                   surface = tool_name](std::string_view text) {
        return registry->ResolveToolReferences(text, surface);
    };

    // A field the tool's closed schema does not declare is refused before
    // anything else sees the call -- no rule, no prompt, no hook: ignored, it
    // would leave the model believing it asked for something it did not get
    // (a removed field's name, a misspelling). Named, with the tool's fields.
    if (auto unknown = UnknownArguments(tool_name, tool->spec().definition.input_schema, input);
        !unknown.empty()) {
        prepared.denial = ErrorResult(tool_use_id, unknown);
        return prepared;
    }

    // The confinement verdict rides out on the prepared invocation so Execute
    // can re-check it: the two phases are separated by the rest of the round's
    // gating, including Ask prompts that can sit for minutes.
    const Verdict verdict = Explain(*tool, input, ctx);
    const PermissionMode mode = verdict.mode;
    const bool ask_grantable = verdict.ask_grantable;
    prepared.path_confinement_checked = verdict.confinement_checked;
    prepared.was_inside_project_root = verdict.inside_project_root;
    prepared.approved_path = verdict.confined_path;

    if (mode == PermissionMode::AlwaysDeny) {
        // The rule rides along: the model reads WHY (a deny rule on writes is
        // not worth retrying; a missing grant under allow-only is the user's
        // to change), in its own words -- what the rule says, never the
        // config file or preset it is written in. That is the operator's:
        // the log, the prompt and /permissions carry `reason`.
        ctx.logger.info("session {}: denied '{}': {}", ctx.session_id, tool_name,
                        verdict.reason);
        prepared.denial =
            ErrorResult(tool_use_id, "permission denied for tool: " + tool_name + " (" +
                                         verdict.model_reason + ")");
        return prepared;
    }

    // --- core.pre_tool_use: the hook veto seam --------------------------------
    //
    // Placed AFTER the AlwaysDeny short-circuit -- a hook never sees a call the
    // policy already denied; hooks only narrow -- and BEFORE grants/Ask: a hook
    // deny suppresses the prompt entirely, which is the point (a guard that
    // denies must not still put a modal in front of the operator).
    //
    // HOOKS ONLY NARROW: everything above this line (mode lattice, precedence
    // chains, out-of-workdir fold, run mode) is final. A
    // hook can deny what policy allowed; it can never allow what policy
    // denied, because no path from here can raise `mode`.
    if (hooks_ != nullptr) {
        auto labels = hook_labels(tool_name, input);
        nlohmann::json payload{{"session_id", ctx.session_id},
                               {"tool_use_id", tool_use_id},
                               {"tool_name", tool_name},
                               {"permission_key", std::move(labels.permission_key)},
                               {"plugin", std::move(labels.plugin)},
                               {"tool_input", input}};
        if (auto blocked = hooks_->Emit(hooks::kPreToolUse, std::move(payload),
                                        ctx.is_cancelled)) {
            ctx.logger.warn("session {}: pre_tool_use hook blocked '{}': {}", ctx.session_id,
                            tool_name, *blocked);
            prepared.denial = ErrorResult(tool_use_id, "blocked by hook: " + *blocked);
            return prepared;
        }
    }

    if (mode == PermissionMode::Ask) {
        const PermissionDisclosure disclosure = tool->Disclose(input, ctx);
        if (!ask_grantable || !SatisfiedByGrants(disclosure)) {
            // core.permission_prompted: observe-only, fired the moment a human
            // is about to be asked. The natural feed for a desktop
            // notification -- "the agent is waiting on you" -- which is the
            // consumer story for it.
            if (hooks_ != nullptr) {
                auto labels = hook_labels(tool_name, input);
                nlohmann::json payload{{"session_id", ctx.session_id},
                                       {"tool_name", tool_name},
                                       {"permission_key", std::move(labels.permission_key)},
                                       {"plugin", std::move(labels.plugin)},
                                       {"summary", disclosure.summary}};
                hooks_->EmitAsync(hooks::kPermissionPrompted, std::move(payload));
            }
            PermissionRequest request;
            request.session_id = ctx.session_id;
            request.tool_name = tool_name;
            request.plugin = registry_.PluginOf(registry_.PermissionKeyFor(tool_name));
            request.tool_input = input;
            request.summary = disclosure.summary;
            request.reason = verdict.reason;
            request.ask_causes = verdict.ask_causes;
            request.project_root = CanonicalRoot(ctx.project_root);
            // The prompt offers only what the operator does NOT already hold:
            // a compound command sharing binaries with an earlier one
            // (`cd x; ls a | wc -l`, then `cd x; ls a | grep something`)
            // re-listed every already-granted binary on every prompt --
            // prompt-fatigue noise, since a held key is an idempotent insert.
            // The conjunction above keeps running on the UNFILTERED
            // disclosure, so the prompt/no-prompt decision is unchanged; and
            // two words resolving to the same binary (`ls` and `/bin/ls` in
            // one command) dedupe to the first offer -- they mint the same
            // key anyway. The granted-subset-of-offered filter downstream
            // still bounds the answer, now to what THIS prompt showed.
            //
            // And it offers only grants that can answer this ask: one the
            // grants never satisfy (an `ask` pattern demands it, a file the
            // call reads or writes beyond its subject asks, the disclosure
            // could not name everything) offers none -- `/bin/ls *` for a
            // read outside the project would mint a standing grant and
            // still leave this very prompt, and its next asking, in place.
            // Allow once and deny are the choices then.
            PermissionDisclosure shown = disclosure;
            shown.grants.clear();
            if (ask_grantable && disclosure.complete) {
                std::unordered_set<std::string> shown_keys;
                for (const auto& offer : disclosure.grants) {
                    if (grants_->Holds(offer.key)) continue;
                    if (!shown_keys.insert(offer.key).second) continue;
                    shown.grants.push_back(offer);
                }
            }
            request.disclosure = std::move(shown);

            // A grant another session of the unit mints while this waits may
            // answer it: the same test as above, on the full disclosure.
            std::function<bool()> covered;
            if (ask_grantable) {
                covered = [this, &disclosure] { return SatisfiedByGrants(disclosure); };
            }
            const PermissionResponse response = AskHuman(request, covered);
            if (response.decision == PermissionDecision::Deny) {
                // The operator's message is the whole point of "deny with
                // message": the model reads WHY, not just that it was refused.
                std::string text = "permission denied by user for tool: " + tool_name;
                if (!response.deny_message.empty()) {
                    text += "\nmessage from the user: " + response.deny_message;
                }
                if (response.stop_turn) text += "\nthe user stopped the turn here";
                prepared.denial = ErrorResult(tool_use_id, text);
                prepared.stop_turn = response.stop_turn;
                return prepared;
            }
            // Only keys this prompt actually offered may be remembered: a
            // checker must not be able to grant something the operator was never
            // shown. This is the AUTHORITY for the rule -- it runs for every
            // checker kind, wire responses (already filtered at the boundary,
            // see proto_convert.hpp) and plugin advisors alike -- and is why a
            // hostile client or a runaway advisor can mint nothing.
            const auto& offered = request.disclosure.grants;
            for (const auto& key : response.granted_keys) {
                const bool disclosed =
                    std::any_of(offered.begin(), offered.end(),
                                [&key](const GrantOffer& offer) { return offer.key == key; });
                if (disclosed) grants_->Add(key);
            }
        }
    }

    prepared.path_permitted = PathPermittedFor(*tool, input, ctx);
    return prepared;
}

PermissionResponse ToolExecutor::AskHuman(const PermissionRequest& request,
                                          const std::function<bool()>& covered) {
    if (!covered) return checker_.check(request);
    PermissionRelease release;
    const auto release_if_covered = [this, &covered, &release] {
        if (run_mode_.load(std::memory_order_relaxed) != PermissionRunMode::AllowOnly &&
            covered()) {
            release.Release();
        }
    };
    // Watching before the last look: a grant landing between the caller's
    // test and the watch is seen by one of the two.
    const GrantSet::Watching watching = grants_->Watch(release_if_covered);
    release_if_covered();
    if (release.released()) return PermissionResponse{PermissionDecision::Allow, {}};
    return checker_.check_releasable(request, release);
}

std::function<bool(const std::filesystem::path&)> ToolExecutor::PathPermittedFor(
    const Tool& tool, const nlohmann::json& input, const ToolContext& ctx) const {
    if (!tool.path_confinement_supported()) return nullptr;
    const std::string permission_key(registry_.PermissionKeyFor(tool.spec().name));
    // A plugin model owns its tools' verdicts; spec patterns are not its
    // vocabulary, so they do not second-guess it per file.
    if (ClaimantFor(models_, permission_key) != nullptr) return nullptr;
    const std::string& key = permission_key;
    // Only a pattern rule can tell one file from another: every other input
    // to the mode is the same for each file of one call. No rules for this
    // tool -> nothing to exclude, and the walk pays nothing.
    if (!policy_.has_patterns(key)) return nullptr;

    // The call's own subject, exactly as Explain computed it: the canonical
    // path, the raw one when it does not resolve, none when absent. Outside
    // the project when it resolves there or not at all, as the gate folds it.
    std::optional<std::string> root_subject;
    bool root_outside = false;
    bool root_resolved = false;
    if (auto typed = tool.ExtractPath(input)) {
        const ConfineResult confined = confine(ctx.project_root, *typed, /*must_exist=*/false);
        root_subject = confined.ok ? confined.absolute_path.string() : *typed;
        root_outside = !confined.ok || confined.outside_project_root;
        root_resolved = confined.ok;
    }
    // A walked file is outside when it does not sit under the canonical root.
    // The walk yields canonical paths under its (confined) root without
    // following links, so a lexical test is exact.
    std::error_code root_ec;
    const std::filesystem::path canonical_root =
        std::filesystem::weakly_canonical(ctx.project_root, root_ec);

    // A snapshot, not a reference: the predicate runs inside execute(),
    // possibly on a pool thread, while the worker may swap policies
    // (SetPolicies) for the next turn.
    if (!policy_snapshot_) policy_snapshot_ = std::make_shared<const PermissionPolicy>(policy_);
    const std::shared_ptr<const PermissionPolicy> own = policy_snapshot_;
    // The run mode wraps both sides like it wraps the call: under bypass an
    // `ask` file is approved exactly as a direct call to it would be, and
    // under allow-only it is withheld.
    const PermissionRunMode run_mode = run_mode_.load(std::memory_order_relaxed);
    struct Judged {
        PermissionMode mode;
        // The `ask` patterns naming this subject, tagged by policy and rule.
        std::set<std::string> ask_patterns;
    };
    // The gate's own folds, per subject: the call rule, the outside rule for
    // a subject outside the project (against no path when it did not
    // resolve, as the gate judges it).
    // A walk outside the project may run in a read root (a reads-only rule's
    // outside default is lifted there, as Explain lifts it for the root).
    const std::vector<std::filesystem::path> read_roots =
        root_outside && own->reads_only(key) ? registry_.ReadRootsFor(ctx.project_root)
                                             : std::vector<std::filesystem::path>{};
    auto judge = [own, key, run_mode, read_roots](const std::optional<std::string>& subject,
                                                  bool outside, bool resolved) {
        PatternSubjects subjects;
        subjects.whole = subject;
        const std::optional<std::filesystem::path> absolute =
            outside && subject && resolved ? std::optional<std::filesystem::path>(*subject)
                                           : std::nullopt;
        const bool in_root = absolute && InReadRoot(*absolute, read_roots);
        Judged judged{PermissionMode::AlwaysAllow, {}};
        const auto note = [&judged](std::string_view tag, std::vector<std::string> globs) {
            for (auto& glob : globs) judged.ask_patterns.insert(std::string(tag) + glob);
        };
        const auto fold = [&](const PermissionPolicy& policy, const std::string& whose) {
            judged.mode =
                most_restrictive(judged.mode, policy.mode_for(key, subjects, /*subject_is_path=*/true));
            note(whose + "call:",
                 policy.ask_patterns_matching(key, subjects, /*subject_is_path=*/true));
            if (outside) {
                judged.mode = most_restrictive(
                    judged.mode, policy.outside_mode_for(key, absolute, nullptr, in_root));
                note(whose + "outside:",
                     policy.outside_ask_patterns_matching(key, absolute, in_root));
            }
        };
        fold(*own, "own:");
        judged.mode = apply_run_mode(judged.mode, run_mode);
        return judged;
    };
    // A file is permitted when its mode is no stricter than the call's own:
    // the approval the call got (a prompt answered, a rule that allowed it)
    // covers every file the rules treat alike, and nothing a rule treats
    // more strictly -- a deny pattern, or an ask pattern that would have
    // prompted for that file by name. The last needs its own test: an ask
    // pattern's file resolves to Ask, which an approved Ask call equals. The
    // approval covers only the ask patterns the root itself fell under: a
    // root asked about as `/data/*` says nothing for a file `**/*.key` asks
    // about.
    const Judged reference = judge(root_subject, root_outside, root_resolved);
    return [judge, reference, canonical_root](const std::filesystem::path& absolute) {
        const std::filesystem::path relative = absolute.lexically_relative(canonical_root);
        const bool outside = relative.empty() || *relative.begin() == "..";
        const Judged file = judge(absolute.string(), outside, /*resolved=*/true);
        if (file.mode < reference.mode) return false;
        if (file.mode != PermissionMode::Ask) return true;
        return std::includes(reference.ask_patterns.begin(), reference.ask_patterns.end(),
                             file.ask_patterns.begin(), file.ask_patterns.end());
    };
}

llm::ToolResultBlock ToolExecutor::Execute(const PreparedInvocation& prepared,
                                           ToolContext& ctx,
                                           std::optional<nlohmann::json>* turn_result,
                                           std::optional<std::string>* turn_failure) {
    if (prepared.denial) {
        return *prepared.denial;
    }

    // The checks before execute() run plugin code too (is_cancelled, the
    // tool's confinement virtuals): contained like execute() below, since
    // this function NEVER THROWS.
    try {
        // Checked here rather than in Prepare: a cancellation that lands between
        // the gating phase and this call still denies the call, which matters now
        // that the two phases can be separated by the rest of the round's gating.
        if (ctx.is_cancelled && ctx.is_cancelled()) {
            return ErrorResult(prepared.tool_use_id,
                               "cancelled before execution: " + prepared.tool_name);
        }

        // TOCTOU re-check. The confinement classification in Prepare is not a lock:
        // between the two phases -- possibly minutes, if an Ask sat on a human --
        // the model can rename a symlink onto the path with a parallel bash call
        // and route the operation outside project_root while the approved verdict
        // said inside. Re-run the same confine() and refuse an inside->outside
        // DIVERGENCE. A Prepare-time OUTSIDE verdict is not a divergence: the
        // out-of-workdir fold already priced it in (possibly allowing it), so
        // second-guessing it here would deny what the operator explicitly allowed.
        // An unresolvable path fails closed, but only against a recorded inside:
        // a recorded outside (or an unchecked call) is the executor's own
        // classification and stays final.
        if (prepared.path_confinement_checked && prepared.tool->path_confinement_supported()) {
            if (auto path = prepared.tool->ExtractPath(prepared.input)) {
                const ConfineResult resolved =
                    confine(ctx.project_root, *path, /*must_exist=*/false);
                if (prepared.was_inside_project_root &&
                    (!resolved.ok || resolved.outside_project_root)) {
                    return ErrorResult(
                        prepared.tool_use_id,
                        "path escaped the workspace between approval and execution: " + *path);
                }
                // Retargeted on the same side (a link swapped to .env inside, or
                // from an allowed outside file to another): the approval was for
                // the file it resolved to then.
                // Unresolvable then (a loop) and resolvable now is a change too:
                // the approval priced an unknown path, not this one.
                if (resolved.ok && resolved.absolute_path != prepared.approved_path) {
                    return ErrorResult(prepared.tool_use_id,
                                       "path changed between approval and execution: " + *path);
                }
            }
        }
    } catch (const std::exception& error) {
        ctx.logger.warn("tool '{}': the checks before running it threw: {}", prepared.tool_name,
                        error.what());
        return ErrorResult(prepared.tool_use_id,
                           "tool '" + prepared.tool_name + "' failed: " + error.what());
    } catch (...) {
        ctx.logger.warn("tool '{}': the checks before running it threw a non-standard exception",
                        prepared.tool_name);
        return ErrorResult(prepared.tool_use_id,
                           "tool '" + prepared.tool_name +
                               "' failed with an unrecognized exception");
    }

    // Same never-throws contract as Prepare, same reasoning: execute() is
    // plugin code reading model-written input, and the call is already
    // persisted. The catch moved here from the old Run() so a parallel caller
    // gets the guarantee without composing through Run().
    // The per-file permission predicate lives on the context exactly as long
    // as execute() runs -- cleared on every exit, a throw included.
    struct PathPermittedScope {
        ToolContext& ctx;
        ~PathPermittedScope() { ctx.path_permitted = nullptr; }
    } path_permitted_scope{ctx};
    ctx.path_permitted = prepared.path_permitted;
    // Only a background request landing from here on applies to this call
    // (see CancelToken::RequestBackground).
    ctx.background_base = ctx.cancel_token ? ctx.cancel_token->BackgroundGeneration() : 0;

    try {
        ToolResult result = prepared.tool->execute(prepared.input, ctx);

        llm::ToolResultBlock block;
        block.tool_use_id = prepared.tool_use_id;
        block.is_error = result.is_error;
        // Never emit an empty or whitespace-only text block: `touch x` succeeds
        // silently, and an empty block is a hard 400 on the Anthropic wire
        // format -- while a whitespace-only one (a command whose whole output
        // is a bare newline) passes every empty() check and still gets trimmed
        // to empty by strict OpenAI-compatible backends (Databricks via
        // LiteLLM rejects it with "Each message must include content or tool
        // calls"), wedging the session on a result that is already persisted.
        // Systemic here rather than per-tool, since any tool can produce no
        // output.
        if (result.content_text.find_first_not_of(" \t\r\n\f\v") == std::string::npos) {
            result.content_text = "(no output)";
        }
        block.content.push_back(llm::TextBlock{std::move(result.content_text)});
        block.display = std::move(result.display);
        // A call sets one of the two at most (ToolResult); one that sets both
        // is a tool bug, and the failure wins -- a value reported beside it
        // cannot be trusted as the turn's result.
        if (result.turn_failure) result.turn_result.reset();
        if (turn_result != nullptr && !result.is_error && result.turn_result) {
            *turn_result = std::move(result.turn_result);
        }
        if (turn_failure != nullptr && !result.is_error && result.turn_failure) {
            *turn_failure = std::move(result.turn_failure);
        }
        return block;
    } catch (const std::exception& error) {
        ctx.logger.warn("tool '{}' threw: {}", prepared.tool_name, error.what());
        return ErrorResult(prepared.tool_use_id,
                           "tool '" + prepared.tool_name + "' failed: " + error.what());
    } catch (...) {
        ctx.logger.warn("tool '{}' threw a non-standard exception", prepared.tool_name);
        return ErrorResult(prepared.tool_use_id,
                           "tool '" + prepared.tool_name +
                               "' failed with an unrecognized exception");
    }
}

std::optional<ToolExecutor::Verdict> ToolExecutor::Explain(
    const std::string& tool_name, const nlohmann::json& input, const ToolContext& ctx,
    bool* grants_satisfy, const config::PresetStates* preset_states) const {
    const std::shared_ptr<Tool> tool = registry_.Find(tool_name);
    if (tool == nullptr) return std::nullopt;
    // The states the live gate hands this tool (the agent loop picks its own
    // by the tool's plugin): a rule or a disclosure that reads them must see
    // them in a dry run too.
    ToolContext local = ctx;
    if (preset_states != nullptr) {
        local.preset_states = preset_states;
        local.preset_state = config::PresetStateOf(
            *preset_states, registry_.PluginOf(registry_.PermissionKeyFor(tool_name)));
    }
    Verdict verdict = Explain(*tool, input, local);
    if (grants_satisfy != nullptr) {
        *grants_satisfy = verdict.mode == PermissionMode::Ask && verdict.ask_grantable &&
                          SatisfiedByGrants(tool->Disclose(input, local));
    }
    return verdict;
}

ToolExecutor::HookLabels ToolExecutor::hook_labels(const std::string& tool_name,
                                                   const nlohmann::json& input) const {
    (void)input;
    HookLabels labels;
    labels.permission_key = std::string(registry_.PermissionKeyFor(tool_name));
    labels.plugin = registry_.PluginOf(labels.permission_key);
    return labels;
}

bool ToolExecutor::SatisfiedByGrants(const PermissionDisclosure& disclosure) const {
    // An incomplete or empty disclosure never satisfies the conjunction. This is
    // a logic requirement, not a judgement about which programs are dangerous:
    // "nothing to check" must not evaluate to "check passed", or an invocation we
    // could not name would authorise itself while holding no grants at all.
    //
    // Note what this deliberately does NOT do: it does not second-guess a grant.
    // If the operator granted /bin/bash, `bash -c '...'` runs unprompted. Refusing
    // that while honouring a grant on git would be an interpreter denylist --
    // the same theatre as an executable allowlist, defeated the same way.
    if (!disclosure.complete || disclosure.grants.empty()) return false;

    std::vector<std::string> keys;
    keys.reserve(disclosure.grants.size());
    for (const auto& offer : disclosure.grants) keys.push_back(offer.key);
    return grants_->HoldsAll(keys);
}

namespace {

std::optional<PermissionAnswer> ResolveSubjectGuarded(const BoundPermissionModel& bound,
                                                      const PermissionSubject& subject) {
    // No model text: a subject's verdict (SubjectVerdict::why) is the
    // operator's alone -- its one caller logs it.
    try {
        auto answer = bound.model->ResolveSubject(SubjectQuery{subject, bound.layer.get()});
        if (answer && !IsKnownMode(answer->mode)) {
            return PermissionAnswer{PermissionMode::AlwaysDeny, UnknownModeWhy(bound, answer->mode),
                                    {}};
        }
        return answer;
    } catch (const std::exception& e) {
        return PermissionAnswer{PermissionMode::AlwaysDeny,
                                "permission model '" + bound.name + "' failed: " + e.what(), {}};
    } catch (...) {
        return PermissionAnswer{PermissionMode::AlwaysDeny,
                                "permission model '" + bound.name + "' failed", {}};
    }
}

}  // namespace

ToolExecutor::SubjectVerdict ToolExecutor::CheckSubject(const SubjectCheck& check,
                                                        ToolContext& ctx) {
    const std::string& key = check.subject.key;
    PermissionMode mode = check.default_mode;
    std::string why = "no " + check.owner + " rule for " + check.subject.kind + " " + key;
    // 1. The owner's own model (and only the owner's).
    // The owner's model, when it answered; else the owner's default.
    AskCause::Kind decided_by = AskCause::Kind::Rule;
    if (const BoundPermissionModel* own = FindByName(models_, check.owner)) {
        if (auto answer = ResolveSubjectGuarded(*own, check.subject)) {
            mode = answer->mode;
            why = std::move(answer->why);
            decided_by = AskCause::Kind::Model;
        }
    }
    // 2. The run mode wraps the decision.
    const PermissionRunMode run_mode = run_mode_.load(std::memory_order_relaxed);
    const PermissionMode wrapped = apply_run_mode(mode, run_mode);
    if (wrapped != mode) {
        why = run_mode == PermissionRunMode::AllowOnly
                  ? "run mode allow-only turns ask into deny (would ask: " + why + ")"
                  : "run mode bypass approves prompts (would ask: " + why + ")";
        mode = wrapped;
    }
    if (mode == PermissionMode::AlwaysDeny) return {false, why};
    if (mode == PermissionMode::AlwaysAllow) return {true, why};

    // 3. Ask: a grant held for the run answers it, else the human does.
    const std::string grant_key = check.owner + ":" + check.subject.kind + ":" + key;
    if (grants_->Holds(grant_key)) return {true, "granted for this run"};
    const std::string label = check.owner + " " + check.subject.kind + " " + key;
    if (hooks_ != nullptr) {
        hooks_->EmitAsync(hooks::kPermissionPrompted,
                          nlohmann::json{{"session_id", ctx.session_id},
                                         {"tool_name", check.owner + ":" + check.subject.kind},
                                         {"permission_key", key},
                                         {"plugin", check.owner},
                                         {"summary", check.summary}});
    }
    PermissionRequest request;
    request.session_id = ctx.session_id;
    request.tool_name = check.owner + ":" + check.subject.kind;
    request.plugin = check.owner;
    request.tool_input = check.subject.attributes;
    request.summary = check.summary;
    request.reason = why;
    request.ask_causes = {AskCause{.kind = decided_by}};
    request.project_root = CanonicalRoot(ctx.project_root);
    request.disclosure.summary = check.summary;
    request.disclosure.grants.push_back(GrantOffer{grant_key, label});
    request.disclosure.complete = true;
    const PermissionResponse response =
        AskHuman(request, [this, &grant_key] { return grants_->Holds(grant_key); });
    if (response.decision == PermissionDecision::Deny) {
        return {false, response.deny_message.empty() ? "denied by the user"
                                                     : "denied by the user: " + response.deny_message};
    }
    for (const auto& granted : response.granted_keys) {
        if (granted == grant_key) grants_->Add(granted);  // only what was offered
    }
    return {true, "allowed by the user"};
}

}  // namespace minimal::tools

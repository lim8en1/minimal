#include "minimal/tools/tool_executor.hpp"

#include <algorithm>
#include <set>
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
                            std::vector<PermissionPolicy> policy_ceilings,
                            std::vector<PermissionModels> models_ceilings,
                            std::vector<std::string> seed_grants,
                            const hooks::HookDispatcher* hooks)
    : registry_(registry),
      checker_(checker),
      policy_(std::move(policy)),
      models_(std::move(models)),
      run_mode_(run_mode),
      policy_ceilings_(std::move(policy_ceilings)),
      models_ceilings_(std::move(models_ceilings)),
      session_grants_(seed_grants.begin(), seed_grants.end()),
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

// An ancestor's binding of the same model, when its ceiling carries one.
const BoundPermissionModel* FindByName(const PermissionModels& models, std::string_view name) {
    for (const auto& bound : models) {
        if (bound.name == name) return &bound;
    }
    return nullptr;
}

// Whose rules a ceiling is, for the reason a call reports: the chain runs
// root first, so its last entry is the parent's.
std::string CeilingLabel(std::size_t index, std::size_t size) {
    return index + 1 == size ? "parent session" : "ancestor session";
}

bool AnyHasPatterns(const std::vector<PermissionPolicy>& policies, const std::string& key) {
    return std::any_of(policies.begin(), policies.end(),
                       [&key](const PermissionPolicy& policy) { return policy.has_patterns(key); });
}

}  // namespace

ToolExecutor::Verdict ToolExecutor::Explain(const Tool& tool, const nlohmann::json& input,
                                           const ToolContext& ctx) const {
    // 1. Whose rules govern this call. The PERMISSION key (the non-alias
    //    name), never the surface name: a rule keeps governing a tool when an
    //    alias changes what the model sees. A tool may route one input to a
    //    sibling's rule (Tool::rule_key_for).
    const std::string_view permission_key = registry_.PermissionKeyFor(tool.spec().name);
    const auto sibling = tool.rule_key_for(input);
    const std::string rule_key =
        sibling ? registry_.SiblingKey(permission_key, *sibling) : std::string(permission_key);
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

    // The pattern subject is computed only when a consuming policy carries
    // pattern rules for this tool -- this executor's or a ceiling's: a
    // pattern-free CHILD must still compute it when an ANCESTOR's rules need
    // matching. A canonical path anchors patterns like
    // "**/.env" at "/" for confinement tools; the raw subject stands for
    // everything else (bash's command line).
    PatternSubjects subjects;
    bool subject_is_path = false;
    if (claimant == nullptr &&
        (policy_.has_patterns(rule_key) || AnyHasPatterns(policy_ceilings_, rule_key))) {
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
    if (claimant != nullptr) {
        PermissionAnswer answer =
            ResolveModel(*claimant, tool, permission_key, input, ctx, claimant->layer.get());
        mode = answer.mode;
        why = {std::move(answer.why), std::move(answer.model_why)};
    } else if (registry_.IsReserved(permission_key)) {
        // A dynamic tool in a reserved namespace that no model governs (its
        // plugin registered none, or none is bound to this preset). Fail
        // closed to a human.
        mode = PermissionMode::Ask;
        why = {"no permission model governs " + std::string(permission_key),
               "no rule covers this call"};
    } else {
        mode = policy_.mode_for(rule_key, subjects, subject_is_path, &why);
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
    if (mode != PermissionMode::AlwaysDeny && outside && claimant == nullptr) {
        PermissionReason outside_why;
        const PermissionMode folded =
            policy_.outside_mode_for(rule_key, outside_path, &outside_why);
        tighten(folded, [&] {
            return PermissionReason{"outside the project: " + outside_why.text,
                                    "outside the project: " + outside_why.model};
        });
    }

    // 3. The ceiling chain, when one was handed down: a child is never more
    //    permissive than any session above it. The same resolution against
    //    each ancestor's rules -- each can only tighten -- before run mode, so
    //    the clamped run mode still wraps the whole decision.
    if (mode != PermissionMode::AlwaysDeny) {
        if (claimant != nullptr) {
            for (std::size_t i = 0; i < models_ceilings_.size(); ++i) {
                const BoundPermissionModel* above = FindByName(models_ceilings_[i], claimant->name);
                if (above == nullptr) continue;
                const PermissionAnswer answer =
                    ResolveModel(*above, tool, permission_key, input, ctx, above->layer.get());
                tighten(answer.mode, [&] {
                    const std::string whose = CeilingLabel(i, models_ceilings_.size()) + ": ";
                    return PermissionReason{whose + answer.why, whose + answer.model_why};
                });
            }
        } else {
            for (std::size_t i = 0; i < policy_ceilings_.size(); ++i) {
                const PermissionPolicy& above = policy_ceilings_[i];
                const std::string whose = CeilingLabel(i, policy_ceilings_.size());
                PermissionReason ceiling_why;
                const PermissionMode ceiling_mode =
                    above.mode_for(rule_key, subjects, subject_is_path, &ceiling_why);
                tighten(ceiling_mode, [&] {
                    return PermissionReason{whose + ": " + ceiling_why.text,
                                            whose + ": " + ceiling_why.model};
                });
                if (outside) {
                    const PermissionMode folded =
                        above.outside_mode_for(rule_key, outside_path, &ceiling_why);
                    tighten(folded, [&] {
                        const std::string where = whose + ", outside the project: ";
                        return PermissionReason{where + ceiling_why.text,
                                                where + ceiling_why.model};
                    });
                }
            }
        }
    }

    // 3b. Files the call writes beyond its own subject (bash's output
    //     redirects): each target is a write judged by the tool's sibling
    //     path rule, outside-the-project fold and ceiling chain included,
    //     folded like everything above. A write that is not allowed outright
    //     is not a binary's to wave through either: a grant on `jq` vouches
    //     for running jq, never for where its output lands.
    //     A target the tool cannot resolve (`> ~/.bashrc`, `> $OUT`) could be
    //     anywhere: it is judged as a write outside the project to an unknown
    //     path, so it is never freer than that, however freely the tool runs.
    bool write_restricts = false;
    if (mode != PermissionMode::AlwaysDeny && claimant == nullptr) {
        const auto writes =
            tool.write_rule().empty() ? Tool::FileWrites{} : tool.WritesFiles(input, ctx);
        if (!writes.paths.empty() || writes.unresolved) {
            const std::string write_key = registry_.SiblingKey(permission_key, tool.write_rule());
            const auto judge = [&](const PermissionPolicy& policy, std::string_view who) {
                // One target: its path when resolved, nullopt when not.
                const auto judge_one = [&](const std::optional<std::filesystem::path>& target) {
                    const ConfineResult where =
                        target ? confine(ctx.project_root, target->string(), /*must_exist=*/false)
                               : ConfineResult{};
                    PatternSubjects path_subject;
                    if (target) {
                        path_subject.whole =
                            where.ok ? where.absolute_path.string() : target->string();
                    }
                    PermissionReason write_why;
                    PermissionMode target_mode = policy.mode_for(
                        write_key, path_subject, /*subject_is_path=*/true, &write_why);
                    if (!where.ok || where.outside_project_root) {
                        PermissionReason outside_why;
                        const PermissionMode folded = policy.outside_mode_for(
                            write_key,
                            where.ok ? std::optional(where.absolute_path) : std::nullopt,
                            &outside_why);
                        if (folded < target_mode) {
                            target_mode = folded;
                            write_why = {"outside the project: " + outside_why.text,
                                         "outside the project: " + outside_why.model};
                        }
                    }
                    if (target_mode != PermissionMode::AlwaysAllow) write_restricts = true;
                    tighten(target_mode, [&] {
                        const std::string what =
                            std::string(who) +
                            (target ? "writes `" + target->string() + "`"
                                    : std::string("writes a file whose path the command "
                                                  "computes")) +
                            ": ";
                        return PermissionReason{what + write_why.text, what + write_why.model};
                    });
                };
                for (const auto& target : writes.paths) judge_one(target);
                if (writes.unresolved) judge_one(std::nullopt);
            };
            judge(policy_, "");
            for (std::size_t i = 0; i < policy_ceilings_.size(); ++i) {
                judge(policy_ceilings_[i], CeilingLabel(i, policy_ceilings_.size()) + ": ");
            }
        }
    }

    // 4. The tool's own per-invocation narrowing (the skill tool marks ask-mode
    //    skills): the same most_restrictive fold, and deliberately BEFORE the
    //    run mode -- Bypass washes the narrowed Ask back to allow and
    //    AllowOnly clamps it to deny, exactly like any other Ask. A tool can
    //    tighten its own call, never widen one.
    if (mode != PermissionMode::AlwaysDeny) {
        if (auto narrowed = tool.mode_override_for(input, ctx)) {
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
    // invocation: session grants must not satisfy it (grants are blanket per
    // binary; the pattern is not). The outside rule's ask patterns too, for
    // a path outside the project.
    const auto ask_pattern = [&](const PermissionPolicy& policy) {
        return policy.ask_pattern_matches(rule_key, subjects, subject_is_path) ||
               (outside && policy.outside_ask_pattern_matches(rule_key, outside_path));
    };
    Verdict verdict;
    verdict.ask_grantable =
        claimant != nullptr ||
        (!write_restricts && !ask_pattern(policy_) &&
         std::none_of(policy_ceilings_.begin(), policy_ceilings_.end(), ask_pattern));
    verdict.confinement_checked = checked;
    verdict.inside_project_root = checked && inside;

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
    // plugin code -- rule_key_for, Disclose and execute are all arbitrary native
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

    // The confinement verdict rides out on the prepared invocation so Execute
    // can re-check it: the two phases are separated by the rest of the round's
    // gating, including Ask prompts that can sit for minutes.
    const Verdict verdict = Explain(*tool, input, ctx);
    const PermissionMode mode = verdict.mode;
    const bool ask_grantable = verdict.ask_grantable;
    prepared.path_confinement_checked = verdict.confinement_checked;
    prepared.was_inside_project_root = verdict.inside_project_root;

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
    // chains, out-of-workdir fold, subagent ceilings, run mode) is final. A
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
            PermissionDisclosure shown = disclosure;
            shown.grants.clear();
            std::unordered_set<std::string> shown_keys;
            for (const auto& offer : disclosure.grants) {
                if (session_grants_.count(offer.key) != 0) continue;
                if (!shown_keys.insert(offer.key).second) continue;
                shown.grants.push_back(offer);
            }
            request.disclosure = std::move(shown);

            const PermissionResponse response = checker_.check(request);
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
            // Only keys this invocation actually disclosed may be remembered: a
            // checker must not be able to grant something the operator was never
            // shown. This is the AUTHORITY for the rule -- it runs for every
            // checker kind, wire responses (already filtered at the boundary,
            // see proto_convert.hpp) and plugin advisors alike -- and is why a
            // hostile client or a runaway advisor can mint nothing.
            for (const auto& key : response.granted_keys) {
                const bool disclosed = std::any_of(
                    disclosure.grants.begin(), disclosure.grants.end(),
                    [&key](const GrantOffer& offer) { return offer.key == key; });
                if (disclosed) session_grants_.insert(key);
            }
        }
    }

    prepared.path_permitted = PathPermittedFor(*tool, input, ctx);
    return prepared;
}

std::function<bool(const std::filesystem::path&)> ToolExecutor::PathPermittedFor(
    const Tool& tool, const nlohmann::json& input, const ToolContext& ctx) const {
    if (!tool.path_confinement_supported()) return nullptr;
    const std::string permission_key(registry_.PermissionKeyFor(tool.spec().name));
    // A plugin model owns its tools' verdicts; spec patterns are not its
    // vocabulary, so they do not second-guess it per file.
    if (ClaimantFor(models_, permission_key) != nullptr) return nullptr;
    const auto sibling = tool.rule_key_for(input);
    const std::string key = sibling ? registry_.SiblingKey(permission_key, *sibling) : permission_key;
    // Only a pattern rule can tell one file from another: every other input
    // to the mode is the same for each file of one call. No rules for this
    // tool -> nothing to exclude, and the walk pays nothing.
    const bool own_rules = policy_.has_patterns(key);
    const bool ceiling_rules = AnyHasPatterns(policy_ceilings_, key);
    if (!own_rules && !ceiling_rules) return nullptr;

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
    if (!policy_ceilings_.empty() && !ceilings_snapshot_) {
        ceilings_snapshot_ =
            std::make_shared<const std::vector<PermissionPolicy>>(policy_ceilings_);
    }
    const std::shared_ptr<const PermissionPolicy> own = policy_snapshot_;
    const std::shared_ptr<const std::vector<PermissionPolicy>> ceilings = ceilings_snapshot_;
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
    // resolve, as the gate judges it), each ancestor's ceiling over both.
    auto judge = [own, ceilings, key, run_mode](const std::optional<std::string>& subject,
                                                bool outside, bool resolved) {
        PatternSubjects subjects;
        subjects.whole = subject;
        const std::optional<std::filesystem::path> absolute =
            outside && subject && resolved ? std::optional<std::filesystem::path>(*subject)
                                           : std::nullopt;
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
                judged.mode = most_restrictive(judged.mode, policy.outside_mode_for(key, absolute));
                note(whose + "outside:", policy.outside_ask_patterns_matching(key, absolute));
            }
        };
        fold(*own, "own:");
        if (ceilings) {
            // Tagged by depth: two ancestors' identical globs are two rules.
            for (std::size_t i = 0; i < ceilings->size(); ++i) {
                fold((*ceilings)[i], "above" + std::to_string(i) + ":");
            }
        }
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
            const ConfineResult resolved = confine(ctx.project_root, *path, /*must_exist=*/false);
            if (prepared.was_inside_project_root &&
                (!resolved.ok || resolved.outside_project_root)) {
                return ErrorResult(prepared.tool_use_id,
                                   "path escaped the workspace between approval and execution: " +
                                       *path);
            }
        }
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

std::optional<ToolExecutor::Verdict> ToolExecutor::Explain(const std::string& tool_name,
                                                          const nlohmann::json& input,
                                                          const ToolContext& ctx,
                                                          bool* grants_satisfy) const {
    const std::shared_ptr<Tool> tool = registry_.Find(tool_name);
    if (tool == nullptr) return std::nullopt;
    Verdict verdict = Explain(*tool, input, ctx);
    if (grants_satisfy != nullptr) {
        *grants_satisfy = verdict.mode == PermissionMode::Ask && verdict.ask_grantable &&
                          SatisfiedByGrants(tool->Disclose(input, ctx));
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

    for (const auto& offer : disclosure.grants) {
        if (session_grants_.find(offer.key) == session_grants_.end()) return false;
    }
    return true;
}

std::vector<std::string> ToolExecutor::granted_keys() const {
    std::vector<std::string> keys(session_grants_.begin(), session_grants_.end());
    std::sort(keys.begin(), keys.end());
    return keys;
}

namespace {

std::optional<PermissionAnswer> ResolveSubjectGuarded(const BoundPermissionModel& bound,
                                                      const PermissionSubject& subject) {
    // No model text: a subject's verdict (SubjectVerdict::why) is the
    // operator's alone -- its one caller logs it.
    try {
        return bound.model->ResolveSubject(SubjectQuery{subject, bound.layer.get()});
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
    const auto tighten = [&](PermissionMode candidate, std::string reason) {
        if (candidate < mode) {
            mode = candidate;
            why = std::move(reason);
        }
    };

    // 1. The owner's own model (and only the owner's).
    if (const BoundPermissionModel* own = FindByName(models_, check.owner)) {
        if (auto answer = ResolveSubjectGuarded(*own, check.subject)) {
            mode = answer->mode;
            why = std::move(answer->why);
        }
    }
    // 2. The ceiling chain: each ancestor's binding of the same model.
    for (std::size_t i = 0; i < models_ceilings_.size(); ++i) {
        if (const BoundPermissionModel* above = FindByName(models_ceilings_[i], check.owner)) {
            if (auto answer = ResolveSubjectGuarded(*above, check.subject)) {
                tighten(answer->mode,
                        CeilingLabel(i, models_ceilings_.size()) + ": " + answer->why);
            }
        }
    }
    // 3. The run mode wraps the decision.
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

    // 4. Ask: a session grant answers it, else the human does.
    const std::string grant_key = check.owner + ":" + check.subject.kind + ":" + key;
    if (session_grants_.count(grant_key) != 0) return {true, "granted for this session"};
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
    request.disclosure.summary = check.summary;
    request.disclosure.grants.push_back(GrantOffer{grant_key, label});
    request.disclosure.complete = true;
    const PermissionResponse response = checker_.check(request);
    if (response.decision == PermissionDecision::Deny) {
        return {false, response.deny_message.empty() ? "denied by the user"
                                                     : "denied by the user: " + response.deny_message};
    }
    for (const auto& granted : response.granted_keys) {
        if (granted == grant_key) session_grants_.insert(granted);  // only what was offered
    }
    return {true, "allowed by the user"};
}

}  // namespace minimal::tools

#include "minimal/agent/child_sessions.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/tools/tool_source.hpp"

namespace minimal::agent {

std::vector<std::string> intersect_allowed(const std::vector<std::string>& parent,
                                           const std::vector<std::string>& child) {
    const auto has_star = [](const std::vector<std::string>& list) {
        return std::find(list.begin(), list.end(), "*") != list.end();
    };
    if (has_star(parent)) return child;
    if (has_star(child)) return parent;

    const std::unordered_set<std::string> in_parent(parent.begin(), parent.end());
    std::unordered_set<std::string> seen;
    std::vector<std::string> out;
    for (const auto& name : child) {
        if (in_parent.count(name) != 0 && seen.insert(name).second) out.push_back(name);
    }
    return out;
}

namespace {

ChildStart Failed(ChildStartError error, std::string detail) {
    ChildStart start;
    start.error = error;
    start.detail = std::move(detail);
    return start;
}

// The caller's on_finished, held back until its on_started has returned: a
// child torn down in between (a client closing, server teardown) must not
// report its end before the caller has heard of its start.
struct Finisher {
    std::mutex mu;
    bool started = false;
    std::optional<ChildOutcome> pending;
    std::function<void(const ChildOutcome&)> on_finished;

    void Finished(ChildOutcome outcome) {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!started) {
                pending = std::move(outcome);
                return;
            }
        }
        Call(outcome);
    }
    void Started() {
        std::optional<ChildOutcome> held;
        {
            std::lock_guard<std::mutex> lock(mu);
            started = true;
            held = std::move(pending);
        }
        if (held) Call(*held);
    }

private:
    // Contained like every plugin entry point: a throwing callback is the
    // caller's bug, logged, never the child's or the starter's failure.
    void Call(const ChildOutcome& outcome) {
        if (!on_finished) return;
        try {
            on_finished(outcome);
        } catch (const std::exception& e) {
            common::DefaultLogger().error("a child session's on_finished threw: {}", e.what());
        } catch (...) {
            common::DefaultLogger().error("a child session's on_finished threw");
        }
    }
};

ChildOutcome OutcomeOf(const TurnResult& result) {
    ChildOutcome outcome;
    outcome.stop_reason = result.stop_reason;
    outcome.final_text = result.final_text;
    outcome.turn_result = result.turn_result;
    outcome.turn_failure = result.turn_failure;
    if (result.error) {
        outcome.error = ChildOutcome::Error{result.error->message, result.error->transient};
    }
    outcome.hit_max_turns = result.hit_max_turns;
    return outcome;
}

}  // namespace

void ChildSessions::Wire(SessionRegistry& sessions, session::SessionDatabase& db,
                         const AgentPresetRegistry& presets, Options options) {
    db_ = &db;
    presets_ = &presets;
    options_ = std::move(options);
    sessions_.store(&sessions, std::memory_order_release);  // last: Start reads it first
}

ChildStart ChildSessions::Start(ChildSpec spec) {
    const std::string parent_id = spec.parent_session_id;
    // One snapshot for the whole start: Unwire may clear the member meanwhile.
    SessionRegistry* const sessions = sessions_.load(std::memory_order_acquire);
    std::shared_ptr<Session> parent = sessions != nullptr ? sessions->Find(parent_id) : nullptr;
    if (parent == nullptr || parent->terminated()) {
        return Failed(ChildStartError::kParentGone, "the parent session is not live");
    }
    // The EFFECTIVE preset (loop_), not the sticky Session::preset(): a
    // per-turn agent borrow narrows the parent for this turn, and a child must
    // never be handed the wider sticky lists. Stable while the parent's turn
    // runs, which is where a start comes from (a tool call of the parent's).
    const AgentPreset& parent_preset = parent->loop().preset();
    const std::filesystem::path& project_root = parent->info().project_root;
    // The parent's own preset is the default: the one this turn runs (a
    // per-turn borrow included, as the spawn tool's definition advertised),
    // addressed by the KEY it was resolved with -- never the frontmatter
    // display name, which need not resolve.
    const std::string preset_name =
        !spec.agent_preset.empty() ? spec.agent_preset
        : !parent_preset.key.empty() ? parent_preset.key
                                     : parent->info_snapshot().agent_preset;
    const auto fail = [&preset_name](ChildStartError error, std::string detail) {
        ChildStart start = Failed(error, std::move(detail));
        start.preset_key = preset_name;
        return start;
    };

    // The model, by precedence (child_session_service.hpp): the caller's
    // explicit choice; the preset's own `model:`; the caller's fallback when
    // it resolves; the parent's model.
    std::optional<common::ModelRef> child_model = spec.model;
    // Why a child cannot be built is the operator's (a preset file's error,
    // providers.json and the models it defines): logged here; the caller
    // words what its model reads.
    const auto cannot_start = [&](const std::string& why) {
        logger_.warn("session {}: cannot start a child session with preset '{}'{}: {}", parent_id,
                     preset_name,
                     child_model ? " and model '" + child_model->str() + "'" : std::string(), why);
        return fail(ChildStartError::kUnavailable, why);
    };

    AgentPreset child_preset;
    try {
        if (child_model.has_value()) {
            // Rides straight into Resolve() (not just into params.model_override
            // below) so an unresolvable settings default cannot fail the start
            // ahead of the explicit choice -- the same rescue CreateResolved's
            // own model_override plumbing needs.
            child_preset = presets_->Resolve(preset_name, project_root, &parent_preset, child_model);
        } else if (presets_->PresetDeclaresModel(preset_name, project_root)) {
            // A cheap peek (path search + frontmatter parse), so exactly one
            // real Resolve() is paid for: the preset's own choice stands.
            child_preset = presets_->Resolve(preset_name, project_root, &parent_preset, std::nullopt);
        } else {
            std::optional<common::ModelRef> fallback;
            if (spec.fallback_model) {
                if (presets_->providers().Resolve(*spec.fallback_model) != nullptr) {
                    fallback = spec.fallback_model;
                } else {
                    logger_.warn("session {}: child fallback model '{}' resolves to nothing in "
                                 "providers.json; the child runs on its parent's model",
                                 parent_id, spec.fallback_model->str());
                }
            }
            if (!fallback) fallback = parent_preset.model_ref;
            child_preset = presets_->Resolve(preset_name, project_root, &parent_preset, fallback);
            child_model = std::move(fallback);
        }
    } catch (const std::exception& e) {
        return cannot_start(e.what());
    }

    // --- Inheritance: a child is never more permissive than its parent -------
    //
    // The run mode is clamped and carried as the child's override; the
    // policies travel as the ceiling chain the child's ToolExecutor folds in
    // at resolve time; held grants are copied; allowed lists are intersected.
    if (!spec.system_prefix.empty()) {
        child_preset.system_prompt = spec.system_prefix + "\n" + child_preset.system_prompt;
    }
    child_preset.tools = intersect_allowed(parent_preset.tools, child_preset.tools);
    // Tools a plugin implied for the child's preset (a node's submit_result
    // and report_failure) are exempt from that clamp. They give the child no
    // reach into the world -- they only end its own turn, with a result or a
    // failure -- and a child that lost them could not end its task at all.
    // The ancestors' permission rules still bind them as ceilings, like any
    // other call the child makes.
    for (const auto& key : child_preset.implied_tools) {
        if (std::find(child_preset.tools.begin(), child_preset.tools.end(), key) ==
            child_preset.tools.end()) {
            child_preset.tools.push_back(key);
        }
    }
    // Skills are already clamped INSIDE Resolve (against this parent's map) --
    // they must be, because a preload entry is consumed at resolve time and a
    // post-resolve clamp could not stop the prompt injection.
    // Tool-source members intersect per source: a source the parent lacks
    // contributes nothing, whatever the child preset says.
    {
        std::map<std::string, std::vector<std::string>> clamped;
        for (const auto& [source, members] : child_preset.tool_sources) {
            const auto parent_members = parent_preset.tool_sources.find(source);
            if (parent_members == parent_preset.tool_sources.end()) continue;
            auto kept = intersect_allowed(parent_members->second, members);
            if (!kept.empty()) clamped.emplace(source, std::move(kept));
        }
        child_preset.tool_sources = std::move(clamped);
    }

    // The preset's `steps` is a ceiling on the child's tool rounds: a start
    // may lower it, never raise it (and an unbounded request under a bounded
    // preset inherits the bound).
    std::optional<int> turns =
        spec.max_turns.has_value() && *spec.max_turns > 0 ? spec.max_turns : std::nullopt;
    if (child_preset.steps.has_value() && *child_preset.steps > 0 &&
        (!turns.has_value() || *turns > *child_preset.steps)) {
        turns = *child_preset.steps;
    }

    // The caller's last word, before anything exists: what it may refuse
    // depends on the resolved preset (a contract its input must meet), and
    // the seed may need the plan to be worded (the round bound).
    std::string task = std::move(spec.task);
    if (spec.prepare) {
        std::string refusal;
        try {
            refusal = spec.prepare(ChildPlan{preset_name, child_preset, turns}, task);
        } catch (const std::exception& e) {
            // The caller's bug, logged for the operator; nothing exists yet.
            logger_.error("session {}: a child start's prepare threw: {}", parent_id, e.what());
            refusal = "the child could not be prepared";
        }
        if (!refusal.empty()) return fail(ChildStartError::kRefused, std::move(refusal));
    }

    // A child whose preset requires a member that cannot come up DOES NOT
    // START: checked here, before any row exists, so the failure names the
    // MEMBER and lands as the caller's result.
    for (const auto& [source_name, members] : child_preset.tool_sources) {
        const std::shared_ptr<tools::ToolSource> source =
            options_.tool_sources != nullptr ? options_.tool_sources->Find(source_name) : nullptr;
        for (const auto& member : members) {
            std::string error;
            bool up = false;
            if (source == nullptr) {
                error = "no loaded plugin provides tool source '" + source_name + "'";
            } else {
                try {
                    up = source->Activate(member, error);
                } catch (const std::exception& e) {
                    error = e.what();
                } catch (...) {
                    error = "tool source '" + source_name + "' threw";
                }
            }
            if (!up) {
                // Why the member is down (mcps.json, an unset env variable, a
                // command not on PATH) is the operator's: logged, not told.
                logger_.warn("session {}: child preset '{}' requires {} member '{}', which is "
                             "unavailable: {}",
                             parent_id, preset_name, source_name, member, error);
                return fail(ChildStartError::kSourceUnavailable, member);
            }
        }
    }

    // The DATABASE mints the id, so the row exists before the Session does --
    // the same ordering SessionServiceImpl::CreateSession owns, with the same
    // rollback obligation below. The parent's row exists by construction, so
    // the parent_session_id foreign key holds.
    session::SessionSummary row;
    try {
        // No retention class: a child's transcript lives and goes with its
        // root's (see SessionLinks).
        session::SessionLinks links;
        links.origin = "subagent";
        row = db_->CreateSession(/*name=*/"", parent_id, project_root.string(), preset_name,
                                 std::nullopt, links);
    } catch (const std::exception& e) {
        // The store's error (sqlite's words, session ids) is the operator's.
        logger_.warn("session {}: could not record a child session: {}", parent_id, e.what());
        return fail(ChildStartError::kNotRecorded, e.what());
    }

    SessionParams params;
    params.session_id = row.session_id;
    params.parent_session_id = parent_id;
    params.group_id = parent->group_id();
    params.agent_preset = preset_name;
    params.project_root = project_root;
    params.run_mode_override = tools::clamp_run_mode(parent->run_mode(), child_preset.run_mode);
    params.seed_grants = parent->granted_keys();
    // THE CEILING CHAIN: the parent's own chain, then the parent's own rules.
    // Handing down only the parent's rules let a grandchild escape its
    // grandparent's (a parent's rules may be wider than the ceilings it is
    // itself bound by).
    params.policy_ceilings = parent->policy_ceilings();
    params.policy_ceilings.push_back(parent->policy());
    params.permission_models_ceilings = parent->permission_models_ceilings();
    params.permission_models_ceilings.push_back(parent->permission_models());
    // Withheld from the parent is withheld from the child: neither the
    // child's preset nor its tools list can reopen what a session above it
    // may not have.
    params.withheld_tools = parent->withheld_tools();
    for (auto& name : spec.withheld_tools) {
        if (std::find(params.withheld_tools.begin(), params.withheld_tools.end(), name) ==
            params.withheld_tools.end()) {
            params.withheld_tools.push_back(std::move(name));
        }
    }
    // The model decision rides model_override: CreateResolved's ResolveModel
    // honors it for children too. nullopt means the child preset's own
    // declared model stands.
    params.model_override = child_model;
    // A child is part of its parent's run: the run's limits (round gates
    // keyed by the root, its plugin options) reach it unchanged.
    params.root_session_id = parent->root_session_id();
    params.run_options = parent->run_options();
    // Inheritance is OPT-IN for the advisor: the default child answers Ask
    // through its own wire checker -- the human -- even when the parent had an
    // advisor. With advisor_inherit set, the same SELECTION the top-level
    // producer records is recorded here; rpc::FinishSessionWiring composes it
    // against the CHILD's own channels when the registry funnel wires it.
    if (options_.advisor_inherit) {
        params.selected_advisor = options_.advisor;
        params.advisor_timeout = options_.advisor_timeout;
    }
    // Fires on EVERY exit path of the child's single turn (Session: a
    // completed turn, a failure, a cancel, a terminate before the turn ran).
    // Set even without a caller callback: its presence is what makes the
    // session's life one turn.
    auto finisher = std::make_shared<Finisher>();
    finisher->on_finished = std::move(spec.on_finished);
    params.on_turn_finished = [finisher](const TurnResult& result) {
        finisher->Finished(OutcomeOf(result));
    };

    std::shared_ptr<Session> child;
    try {
        child = sessions->CreateResolved(std::move(params), std::move(child_preset), turns);
    } catch (const std::exception& e) {
        // Inserting first is what makes the database the id authority, but it
        // also means a construction failure would leave a message-less session
        // in the picker forever. Same rollback as SessionServiceImpl -- guarded
        // the same way: a delete failure here (locked/corrupt store) must not
        // replace the real construction error with the rollback's own. The
        // orphan stub row left behind on a failed delete is inert.
        try {
            db_->DeleteSession(row.session_id);
        } catch (const std::exception& rollback_error) {
            logger_.warn("session {}: child rollback delete failed: {}", row.session_id,
                         rollback_error.what());
        }
        return cannot_start(e.what());
    }
    const std::string child_id = row.session_id;

    // Announce BEFORE the child produces anything: attaching to the child is a
    // client protocol obligation, and this event is what starts it. The
    // child's own events buffer in its queue until the client gets there.
    parent->EmitEvent(SessionEvent{SubagentStarted{child_id, spec.title, spec.focus}});
    if (spec.on_started) {
        try {
            spec.on_started(child_id);
        } catch (const std::exception& e) {
            logger_.error("session {}: a child start's on_started threw: {}", parent_id,
                          e.what());
        }
    }
    // A refused seed (the child already torn down) still ends it: its
    // on_finished must fire, and Terminate is what fires it for a turn that
    // never ran. Idempotent when the teardown already did.
    if (!child->SubmitSeededTurn(std::move(task))) sessions->Terminate(child_id);
    // Last: an end that came before (a teardown racing this start) is
    // delivered now, once the start is complete.
    finisher->Started();
    logger_.info("session {}: started child session {} (preset '{}')", parent_id, child_id,
                 preset_name);

    ChildStart start;
    start.child_id = child_id;
    start.preset_key = preset_name;
    return start;
}

void ChildSessions::Terminate(const std::string& child_id) {
    SessionRegistry* const sessions = sessions_.load(std::memory_order_acquire);
    if (sessions == nullptr) return;
    // Children only: this service ends what it starts, never a session a
    // client owns.
    const std::shared_ptr<Session> child = sessions->Find(child_id);
    if (child == nullptr || child->info().parent_session_id.empty()) return;
    sessions->Terminate(child_id);
}

}  // namespace minimal::agent

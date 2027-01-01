#include "minimal/agent/child_sessions.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/session_launch.hpp"
#include "minimal/agent/session_naming.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/tools/tool_source.hpp"

namespace minimal::agent {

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
    // The child, once it exists: its task's end is announced unless the
    // session itself is ending (its end is then the session's).
    std::weak_ptr<Session> child;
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
    void SetChild(const std::shared_ptr<Session>& session) {
        std::lock_guard<std::mutex> lock(mu);
        child = session;
    }
    std::shared_ptr<Session> Child() {
        std::lock_guard<std::mutex> lock(mu);
        return child.lock();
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

// What the child's owned task reports when it ends: its end announced to the
// sessions above it (their unit trees mark it done), then the caller's
// callback. `registry` is ChildSessions' own handle: a child ending in the
// registry's final teardown finds it cleared (Unwire ran first) and tells
// nobody -- every stream is closing anyway. `generation`: the task's launch.
std::function<void(const TurnResult&)> TaskFinished(
    std::shared_ptr<std::atomic<SessionRegistry*>> registry, SessionInfo child,
    std::shared_ptr<Finisher> finisher, std::uint64_t generation) {
    return [registry = std::move(registry), child = std::move(child), finisher,
            generation](const TurnResult& result) {
        SessionRegistry* sessions = registry->load(std::memory_order_acquire);
        // A child being terminated has its end announced once, as the
        // session's (SessionRegistry::AfterTerminated), not first as a
        // task's that leaves it open. Keyed on the session's own flag, set
        // as its teardown starts: a task that finished on its own just as
        // the registry let go of the session still says how it ended.
        const auto session = finisher->Child();
        const bool ending = session != nullptr ? session->terminated()
                                               : sessions == nullptr ||
                                                     sessions->Find(child.session_id) == nullptr;
        if (sessions != nullptr && !ending) {
            try {
                sessions->AnnounceToLaunchers(
                    child, SessionEvent{SessionLaunchEnded{child.session_id,
                                                           child.launched_by_session_id,
                                                           child.root_session_id,
                                                           result.stop_reason,
                                                           /*session_ended=*/false,
                                                           generation}});
            } catch (const std::exception& e) {
                common::DefaultLogger().warn("session {}: announcing its task's end failed: {}",
                                             child.session_id, e.what());
            } catch (...) {
                // Whatever it threw: on_finished below is owed exactly once.
                common::DefaultLogger().warn("session {}: announcing its task's end failed",
                                             child.session_id);
            }
        }
        finisher->Finished(OutcomeOf(result));
    };
}

SessionLaunched LaunchedEvent(const SessionInfo& child, const ChildSpec& spec,
                              const std::string& preset_key, std::uint64_t generation) {
    SessionLaunched launched;
    launched.generation = generation;
    launched.session_id = child.session_id;
    launched.launched_by_session_id = child.launched_by_session_id;
    launched.root_session_id = child.root_session_id;
    launched.depth = child.depth;
    launched.title = spec.title;
    launched.agent_preset = preset_key;
    launched.owned = true;
    launched.focus = spec.focus;
    return launched;
}

// A launch announced after its run was already ending (a teardown racing
// the start or continue): the session's end, which may have gone out first,
// is said again, so the last word on the run is its end.
void AnnounceEndAfterLaunch(SessionRegistry& sessions, const Session& child,
                            const SessionInfo& info, std::uint64_t generation) {
    if (!child.terminated()) return;
    sessions.AnnounceToLaunchers(
        info, SessionEvent{SessionLaunchEnded{info.session_id, info.launched_by_session_id,
                                              info.root_session_id, llm::StopReason::Cancelled,
                                              /*session_ended=*/true, generation}});
}

// The launch announcement and the end said after it, contained: they run
// sink code, and a throw escaping here -- past a child that already exists,
// is owned and holds its row -- would skip the seed and Finisher::Started,
// leaving the parent counted busy on a child that never runs.
void AnnounceLaunch(SessionRegistry& sessions, const Session& child, const SessionInfo& info,
                    SessionLaunched launched, common::Logger& logger) {
    const std::uint64_t generation = launched.generation;
    // Each on its own: a launch announcement that threw still owes the end
    // said after it.
    const auto contained = [&](const char* what, const auto& announce) {
        try {
            announce();
        } catch (const std::exception& e) {
            logger.warn("session {}: announcing its {} failed: {}", info.session_id, what,
                        e.what());
        } catch (...) {
            logger.warn("session {}: announcing its {} failed", info.session_id, what);
        }
    };
    contained("launch",
              [&] { sessions.AnnounceToLaunchers(info, SessionEvent{std::move(launched)}); });
    contained("end after its launch",
              [&] { AnnounceEndAfterLaunch(sessions, child, info, generation); });
}

// The caller's on_started, contained for the same reason.
void CallOnStarted(const ChildSpec& spec, const std::string& child_id,
                   const std::string& parent_id, common::Logger& logger) {
    if (!spec.on_started) return;
    try {
        spec.on_started(child_id);
    } catch (const std::exception& e) {
        logger.error("session {}: a child's on_started threw: {}", parent_id, e.what());
    } catch (...) {
        logger.error("session {}: a child's on_started threw", parent_id);
    }
}

}  // namespace

void ChildSessions::Wire(SessionRegistry& sessions, session::SessionDatabase& db,
                         const AgentPresetRegistry& presets, Options options) {
    db_ = &db;
    presets_ = &presets;
    options_ = std::move(options);
    announce_to_->store(&sessions, std::memory_order_release);
    sessions_.store(&sessions, std::memory_order_release);  // last: Start reads it first
}

ChildSessions::Plan ChildSessions::Prepare(Session& parent, ChildSpec& spec) {
    Plan plan;
    const std::string& parent_id = spec.parent_session_id;
    // The EFFECTIVE preset (loop_), not the sticky Session::preset(): the
    // default child preset and the model are what this turn runs (a
    // per-turn borrow and a fallback model included). Stable while the
    // parent's turn runs, which is where a start comes from (a tool call of
    // the parent's).
    const AgentPreset& parent_preset = parent.loop().preset();
    const std::filesystem::path& project_root = parent.info().project_root;
    // The parent's own preset is the default: the one this turn runs (a
    // per-turn borrow included, as the spawn tool's definition advertised),
    // addressed by the KEY it was resolved with -- never the frontmatter
    // display name, which need not resolve.
    plan.preset_key = !spec.agent_preset.empty() ? spec.agent_preset
                      : !parent_preset.key.empty() ? parent_preset.key
                                                   : parent.info_snapshot().agent_preset;
    const auto fail = [&plan](ChildStartError error, std::string detail) {
        ChildStart start = Failed(error, std::move(detail));
        start.preset_key = plan.preset_key;
        plan.failed = std::move(start);
        return std::move(plan);
    };

    // The model, by precedence (child_session_service.hpp): the caller's
    // explicit choice; the preset's own `model:`; the caller's default model
    // when it resolves; the parent's model -- the one this turn runs on, a
    // fallback model included.
    plan.model = spec.model;
    // Why a child cannot be built is the operator's (a preset file's error,
    // providers.json and the models it defines): logged here; the caller
    // words what its model reads.
    const auto cannot_start = [&](const std::string& why) {
        logger_.warn("session {}: cannot start a child session with preset '{}'{}: {}", parent_id,
                     plan.preset_key,
                     plan.model ? " and model '" + plan.model->str() + "'" : std::string(), why);
        return fail(ChildStartError::kUnavailable, why);
    };

    try {
        if (plan.model.has_value()) {
            // Rides straight into Resolve() (not just into params.model_override
            // below) so an unresolvable settings default cannot fail the start
            // ahead of the explicit choice -- the same rescue CreateResolved's
            // own model_override plumbing needs.
            plan.preset = presets_->Resolve(plan.preset_key, project_root, true, plan.model);
        } else if (presets_->PresetDeclaresModel(plan.preset_key, project_root)) {
            // A cheap peek (path search + frontmatter parse), so exactly one
            // real Resolve() is paid for: the preset's own choice stands.
            plan.preset = presets_->Resolve(plan.preset_key, project_root, true, std::nullopt);
        } else {
            std::optional<common::ModelRef> model;
            if (spec.default_model) {
                // Cached only, as a session start resolves: never a catalog
                // fetch on the child-start path.
                if (presets_->providers().ResolveCached(*spec.default_model) != nullptr) {
                    model = spec.default_model;
                } else {
                    logger_.warn("session {}: child default model '{}' resolves to nothing in "
                                 "providers.json; the child runs on its parent's model",
                                 parent_id, spec.default_model->str());
                }
            }
            if (!model) model = parent_preset.model_ref;
            plan.preset = presets_->Resolve(plan.preset_key, project_root, true, model);
            plan.model = std::move(model);
        }
    } catch (const std::exception& e) {
        return cannot_start(e.what());
    }

    // --- Role is the child's own ----------------------------------------------
    //
    // A child runs under its own preset's tools and rules, resolved with the
    // operator's config like any session's (a project-local preset only
    // narrows): what it may do is what that definition says, never what its
    // parent may -- a read-only orchestrator spawns executors that write.
    // What it inherits is the stance (the run mode).
    // The prefix is the session's own (RequestBuilder puts it ahead of the
    // preset body), so a later /agent in the child's tab keeps it; read now,
    // so an unreadable prompt refuses the start before anything exists.
    if (!spec.system_prefix_prompt.empty()) {
        try {
            plan.system_prefix = presets_->LoadPrefixPrompt(spec.system_prefix_prompt);
        } catch (const std::exception& e) {
            return cannot_start(e.what());
        }
    }

    // The preset's `steps` is a ceiling on the child's tool rounds: a start
    // may lower it, never raise it (and an unbounded request under a bounded
    // preset inherits the bound).
    plan.turns =
        spec.max_turns.has_value() && *spec.max_turns > 0 ? spec.max_turns : std::nullopt;
    if (plan.preset.steps.has_value() && *plan.preset.steps > 0 &&
        (!plan.turns.has_value() || *plan.turns > *plan.preset.steps)) {
        plan.turns = *plan.preset.steps;
    }

    // The caller's last word, before anything exists: what it may refuse
    // depends on the resolved preset (a contract its input must meet), and
    // the seed may need the plan to be worded (the round bound).
    plan.task = std::move(spec.task);
    if (spec.prepare) {
        std::string refusal;
        try {
            refusal = spec.prepare(ChildPlan{plan.preset_key, plan.preset, plan.turns}, plan.task);
        } catch (const std::exception& e) {
            // The caller's bug, logged for the operator; nothing exists yet.
            logger_.error("session {}: a child start's prepare threw: {}", parent_id, e.what());
            refusal = "the child could not be prepared";
        } catch (...) {
            logger_.error("session {}: a child start's prepare threw", parent_id);
            refusal = "the child could not be prepared";
        }
        if (!refusal.empty()) return fail(ChildStartError::kRefused, std::move(refusal));
    }

    // A child whose preset requires a member that cannot come up DOES NOT
    // START: checked here, before any row exists, so the failure names the
    // MEMBER and lands as the caller's result.
    for (const auto& [source_name, members] : plan.preset.tool_sources) {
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
                             parent_id, plan.preset_key, source_name, member, error);
                return fail(ChildStartError::kSourceUnavailable, member);
            }
        }
    }
    return plan;
}

ChildStart ChildSessions::Start(ChildSpec spec) {
    const std::string parent_id = spec.parent_session_id;
    // One snapshot for the whole start: Unwire may clear the member meanwhile.
    SessionRegistry* const sessions = sessions_.load(std::memory_order_acquire);
    std::shared_ptr<Session> parent = sessions != nullptr ? sessions->Find(parent_id) : nullptr;
    if (parent == nullptr || parent->terminated()) {
        return Failed(ChildStartError::kParentGone, "the parent session is not live");
    }
    Plan plan = Prepare(*parent, spec);
    if (plan.failed) return std::move(*plan.failed);
    const std::filesystem::path& project_root = parent->info().project_root;
    const auto fail = [&plan](ChildStartError error, std::string detail) {
        ChildStart start = Failed(error, std::move(detail));
        start.preset_key = plan.preset_key;
        return start;
    };

    // The DATABASE mints the id, so the row exists before the Session does --
    // the same ordering SessionServiceImpl::CreateSession owns, with the same
    // rollback obligation below. The parent's row exists by construction, so
    // the launch link holds; the store places the child in its unit (root,
    // depth) and gives it the root's retention class.
    //
    // Named from its title -- its task as the launcher wrote it, what a tab
    // labels it with -- not from its first turn: the seed carries what the
    // caller adds to the task (a round budget), which is no part of a name,
    // and a row named only once its first turn ends is "(unnamed)" to every
    // list while it runs. A blank title falls back to the preset, as a JSON
    // task's does. A default name (SetDefaultName), not a chosen one: a
    // titler may still replace it.
    std::string name = DefaultSessionName(spec.title);
    if (name.empty()) name = plan.preset_key;
    session::SessionSummary row;
    try {
        session::SessionLinks links;
        links.origin = "subagent";
        links.launched_by_session_id = parent_id;
        links.child = true;
        links.system_prefix_prompt = spec.system_prefix_prompt;
        row = db_->CreateSession(/*name=*/"", project_root.string(), plan.preset_key, std::nullopt,
                                 links);
    } catch (const std::exception& e) {
        // The store's error (sqlite's words, session ids) is the operator's.
        logger_.warn("session {}: could not record a child session: {}", parent_id, e.what());
        return fail(ChildStartError::kNotRecorded, e.what());
    }
    // A name is no reason to fail the spawn: unnamed, its first turn names it.
    try {
        if (!db_->SetDefaultName(row.session_id, name)) name.clear();
    } catch (const std::exception& e) {
        logger_.warn("session {}: could not name child session {}: {}", parent_id,
                     row.session_id, e.what());
        name.clear();
    }

    SessionParams params;
    params.session_id = row.session_id;
    params.name = name;
    params.launched_by_session_id = parent_id;
    params.owner_session_id = parent_id;
    params.root_session_id = row.root_session_id.value_or("");
    params.depth = row.depth;
    params.group_id = parent->group_id();
    params.agent_preset = plan.preset_key;
    params.project_root = project_root;
    params.system_prefix_prompt = spec.system_prefix_prompt;
    params.system_prefix = std::move(plan.system_prefix);
    // THE STANCE IS INHERITED: the run mode the user picked for the parent
    // (normal, allow-only, bypass) governs its children too. Grants are not:
    // a grant is one session's approval of one thing, and the child starts
    // with none. Nor are the parent's rules or withheld tools (its role).
    params.run_mode_override = parent->run_mode();
    params.withheld_tools = std::move(spec.withheld_tools);
    // The model decision rides model_override: CreateResolved's ResolveModel
    // honors it for children too. nullopt means the child preset's own
    // declared model stands.
    params.model_override = plan.model;
    // A child is part of its parent's run: the run's plugin options reach it
    // unchanged (its round gates key by the unit's root, set above).
    params.run_options = parent->run_options();
    // Inheritance is OPT-IN for the advisor: the default child answers Ask
    // through its own wire checker -- the human -- even when the parent had an
    // advisor. With advisor_inherit set, the same SELECTION the top-level
    // producer records is recorded here; rpc::FinishSessionWiring composes it
    // against the CHILD's own channels when the registry funnel wires it.
    if (options_.advisor_inherit) {
        params.selected_advisor = options_.advisor;
        params.advisor_timeout = options_.advisor_timeout;
        if (options_.advisors != nullptr) {
            params.advisor_threads = options_.advisors->advisor_threads();
        }
    }
    // Fires on EVERY exit path of the child's task turn (Session: a completed
    // turn, a failure, a cancel, a terminate before the turn ran). Set even
    // without a caller callback: its presence is what makes the session
    // start owned.
    auto finisher = std::make_shared<Finisher>();
    finisher->on_finished = std::move(spec.on_finished);
    SessionInfo child_info;
    child_info.session_id = row.session_id;
    child_info.launched_by_session_id = parent_id;
    child_info.root_session_id = params.root_session_id;
    child_info.depth = params.depth;
    const std::uint64_t generation = sessions->NextLaunchGeneration();
    params.launch_generation = generation;
    params.on_turn_finished = TaskFinished(announce_to_, child_info, finisher, generation);

    // Inserting first is what makes the database the id authority, but it
    // also means a construction failure would leave a message-less session in
    // the picker forever. Same rollback as SessionServiceImpl -- guarded the
    // same way: a delete failure here (locked/corrupt store) must not replace
    // the real construction error with the rollback's own. The orphan stub
    // row left behind on a failed delete is inert. A session built but never
    // published (the registry closed) was already announced to the
    // observers, so a deleted row is reported to them as the parent-gone
    // rollback below does; one never announced is an id they ignore.
    const auto rollback_row = [&] {
        try {
            db_->DeleteSession(row.session_id);
        } catch (const std::exception& rollback_error) {
            logger_.warn("session {}: child rollback delete failed: {}", row.session_id,
                         rollback_error.what());
            return;
        } catch (...) {
            logger_.warn("session {}: child rollback delete failed", row.session_id);
            return;
        }
        try {
            sessions->NotifySessionsDeleted({row.session_id});
        } catch (const std::exception& e) {
            logger_.warn("session {}: telling the observers it was deleted failed: {}",
                         row.session_id, e.what());
        } catch (...) {
            // Inside the construction failure's handler: nothing may replace
            // the error it is returning.
            logger_.warn("session {}: telling the observers it was deleted failed",
                         row.session_id);
        }
    };
    std::shared_ptr<Session> child;
    try {
        child = sessions->CreateResolved(std::move(params), std::move(plan.preset), plan.turns);
    } catch (const std::exception& e) {
        rollback_row();
        logger_.warn("session {}: cannot start a child session with preset '{}': {}", parent_id,
                     plan.preset_key, e.what());
        return fail(ChildStartError::kUnavailable, e.what());
    } catch (...) {
        rollback_row();
        logger_.warn("session {}: cannot start a child session with preset '{}': a "
                     "non-standard exception",
                     parent_id, plan.preset_key);
        return fail(ChildStartError::kUnavailable, "the child session could not be built");
    }
    const std::string child_id = row.session_id;
    finisher->SetChild(child);

    // The parent ended while the child was being built: nobody is left to
    // hear of it (its stream is closed) or to collect its result. The start
    // fails as if the parent were gone at entry; ending the child fires its
    // hook into the finisher, which never delivers it -- on_finished is for
    // a child Start returned. Gone from the registry counts too: a
    // terminate erases the parent before it sets terminated().
    if (parent->terminated() || sessions->Find(parent_id) != parent) {
        // Contained, a non-standard throw included: the start's answer is
        // kParentGone whatever the teardown meets.
        try {
            sessions->Terminate(child_id);
        } catch (const std::exception& e) {
            logger_.error("session {}: ending child {} after its parent ended threw: {}",
                          parent_id, child_id, e.what());
        } catch (...) {
            logger_.error("session {}: ending child {} after its parent ended threw", parent_id,
                          child_id);
        }
        bool deleted = false;
        try {
            db_->DeleteSession(child_id);
            deleted = true;
        } catch (const std::exception& rollback_error) {
            logger_.warn("session {}: child rollback delete failed: {}", child_id,
                         rollback_error.what());
        } catch (...) {
            logger_.warn("session {}: child rollback delete failed", child_id);
        }
        // Its row is gone for good, and the session it was is out of the
        // registry: what the status hub and plugins keep goes too.
        if (deleted) {
            try {
                sessions->NotifySessionsDeleted({child_id});
            } catch (const std::exception& e) {
                logger_.warn("session {}: telling the observers it was deleted failed: {}",
                             child_id, e.what());
            } catch (...) {
                logger_.warn("session {}: telling the observers it was deleted failed",
                             child_id);
            }
        }
        return fail(ChildStartError::kParentGone, "the parent session ended during the start");
    }

    // Announce BEFORE the child produces anything: attaching to the child is a
    // client protocol obligation, and this event is what starts it. The
    // child's own events buffer in its queue until the client gets there.
    AnnounceLaunch(*sessions, *child, child->info(),
                   LaunchedEvent(child->info(), spec, plan.preset_key, generation), logger_);
    CallOnStarted(spec, child_id, parent_id, logger_);
    // A refused seed (the child already torn down) still ends it: its
    // on_finished must fire, and Terminate is what fires it for a turn that
    // never ran. Idempotent when the teardown already did.
    // Contained: a throw here must not skip Started below, which delivers an
    // end held back during on_started.
    if (!child->SubmitSeededTurn(std::move(plan.task), parent_id)) {
        try {
            sessions->Terminate(child_id);
        } catch (const std::exception& e) {
            logger_.error("session {}: ending child {} after a refused seed threw: {}", parent_id,
                          child_id, e.what());
        }
    }
    // Last: an end that came before (a teardown racing this start) is
    // delivered now, once the start is complete.
    finisher->Started();
    logger_.info("session {}: started child session {} (preset '{}')", parent_id, child_id,
                 plan.preset_key);

    ChildStart start;
    start.child_id = child_id;
    start.preset_key = plan.preset_key;
    return start;
}

std::shared_ptr<Session> ChildSessions::Reopen(SessionRegistry& sessions, const Session& parent,
                                               const std::string& child_id,
                                               const std::string& preset_key,
                                               const common::ModelRef& model,
                                               std::vector<std::string> withheld_tools,
                                               std::string& error, bool& busy) {
    busy = false;
    if (options_.settings == nullptr) {
        error = "reopening a stored session is not wired here";
        return nullptr;
    }
    // The resume path every stored session reopens through: its transcript
    // loaded, its stored link, root and depth restored, its group and run
    // options as stored. The preset and model are the task's, so the session
    // resumes on what it will run (and the row says so); the stance is the
    // parent's, and the tools withheld from it are its starter's word again.
    LaunchContext context{sessions,
                          *db_,
                          *options_.settings,
                          logger_,
                          options_.advisors,
                          options_.signal_router,
                          options_.round_gates};
    LaunchRequest request;
    request.session_id = child_id;
    request.agent_preset = preset_key;
    // The model the task resolved to -- the preset's own included -- so the
    // reopen never falls back on whatever the row last ran.
    request.model = model.str();
    request.run_mode = parent.run_mode();
    request.child = LaunchRequest::ChildResume{std::move(withheld_tools), options_.advisor_inherit,
                                               parent.group_id(), parent.run_options()};
    try {
        (void)Launch(context, request);
    } catch (const LaunchError& e) {
        busy = e.code() == LaunchError::Code::kAlreadyExists;
        error = e.what();
        return nullptr;
    }
    auto reopened = sessions.Find(child_id);
    if (reopened == nullptr) error = "the reopened session ended at once";
    return reopened;
}

ChildStart ChildSessions::Continue(const std::string& child_id, ChildSpec spec) {
    const std::string parent_id = spec.parent_session_id;
    SessionRegistry* const sessions = sessions_.load(std::memory_order_acquire);
    std::shared_ptr<Session> parent = sessions != nullptr ? sessions->Find(parent_id) : nullptr;
    if (parent == nullptr || parent->terminated()) {
        return Failed(ChildStartError::kParentGone, "the parent session is not live");
    }

    // The preset the continue was for, on every refusal (ChildStart's
    // contract once the parent is found live): chosen as Prepare chooses it,
    // so an early refusal and a later one name the same preset.
    const std::string& parent_key = parent->loop().preset().key;
    const std::string asked_preset = !spec.agent_preset.empty() ? spec.agent_preset
                                     : !parent_key.empty()      ? parent_key
                                                                : parent->info_snapshot().agent_preset;
    const auto refuse = [&asked_preset](ChildStartError error, std::string detail) {
        ChildStart start = Failed(error, std::move(detail));
        start.preset_key = asked_preset;
        return start;
    };
    // Whose child it is comes from the store: the link a stored child keeps
    // is the same one a live child was built from.
    std::optional<session::SessionSummary> row;
    std::vector<std::string> above;
    try {
        row = db_->GetSession(child_id);
        if (row) above = db_->LauncherChain(child_id);
    } catch (const std::exception& e) {
        logger_.warn("session {}: reading child {} failed: {}", parent_id, child_id, e.what());
        return refuse(ChildStartError::kUnavailable, e.what());
    }
    if (!row) return refuse(ChildStartError::kUnknownSession, child_id);
    if (!row->root_session_id || row->depth == 0) {
        return refuse(ChildStartError::kNotAChild, child_id);
    }
    // Its launcher, or a session above that one in its unit: never a
    // sibling, a cousin or an unrelated session -- a model directs only the
    // runs it (or what it started) launched. The chain stops at the unit's
    // root, as the launch announcements do: a session that launched the
    // root as a run of its own is outside the unit. A person continues any
    // child from its tab.
    if (above.size() > static_cast<std::size_t>(row->depth)) {
        above.resize(static_cast<std::size_t>(row->depth));
    }
    if (std::find(above.begin(), above.end(), parent_id) == above.end()) {
        return refuse(ChildStartError::kNotLaunchedHere, child_id);
    }
    if (row->pruned_at_unix_ms) return refuse(ChildStartError::kPruned, child_id);
    std::shared_ptr<Session> child = sessions->Find(child_id);
    if (child != nullptr && child->owned()) return refuse(ChildStartError::kBusy, child_id);

    // The child keeps the prefix it started with (its row's): a continue's
    // is not read, so an unreadable one cannot refuse it.
    spec.system_prefix_prompt.clear();
    Plan plan = Prepare(*parent, spec);
    if (plan.failed) return std::move(*plan.failed);
    const auto fail = [&plan](ChildStartError error, std::string detail) {
        ChildStart start = Failed(error, std::move(detail));
        start.preset_key = plan.preset_key;
        return start;
    };

    if (child == nullptr) {
        std::string why;
        bool busy = false;
        child = Reopen(*sessions, *parent, child_id, plan.preset_key,
                       plan.model ? *plan.model : plan.preset.model_ref,
                       std::move(spec.withheld_tools), why, busy);
        if (child == nullptr) {
            // Another continue reopened it first: its task is running now.
            if (busy) return fail(ChildStartError::kBusy, child_id);
            logger_.warn("session {}: cannot reopen child {} with preset '{}': {}", parent_id,
                         child_id, plan.preset_key, why);
            return fail(ChildStartError::kUnavailable, why);
        }
    }

    // Only the fields fixed at construction: name and preset change under
    // the child's own worker.
    SessionInfo child_info;
    child_info.session_id = child_id;
    child_info.launched_by_session_id = child->info().launched_by_session_id;
    child_info.root_session_id = child->info().root_session_id;
    child_info.depth = child->info().depth;
    auto finisher = std::make_shared<Finisher>();
    finisher->on_finished = std::move(spec.on_finished);
    finisher->SetChild(child);
    const std::uint64_t generation = sessions->NextLaunchGeneration();
    if (!child->BeginTask(parent_id, TaskFinished(announce_to_, child_info, finisher, generation),
                          generation)) {
        // Another continue (or a start of its own) won the race, or it is
        // ending.
        return fail(ChildStartError::kBusy, child_id);
    }
    // The parent ended while the task was being prepared (or the child
    // reopened): its cascade may have run before the child was its own, and
    // nobody is left to hear of the task. The child is its now, so it ends
    // as an owned run ends with its owner. Gone from the registry counts
    // too, as at a start.
    if (parent->terminated() || sessions->Find(parent_id) != parent) {
        try {
            sessions->Terminate(child_id);
        } catch (const std::exception& e) {
            logger_.error("session {}: ending child {} after its parent ended threw: {}",
                          parent_id, child_id, e.what());
        }
        return fail(ChildStartError::kParentGone, "the parent session ended during the continue");
    }
    // The stance is the parent's for this task, as at a start -- once the
    // task is this parent's (a losing continue must not change another's).
    // Refused only for a child already ending: its teardown reports the
    // task's end, and the continue fails as one that lost to it does.
    if (!child->SetRunMode(parent->run_mode())) {
        return fail(ChildStartError::kBusy, child_id);
    }
    AnnounceLaunch(*sessions, *child, child_info,
                   LaunchedEvent(child_info, spec, plan.preset_key, generation), logger_);
    CallOnStarted(spec, child_id, parent_id, logger_);
    // The task runs under its preset and model, switched to for good on the
    // child's worker before the task's turn: the same context, the new role.
    auto task_switch = std::make_shared<TaskSwitch>(
        TaskSwitch{std::move(plan.preset), plan.model, plan.turns.value_or(0)});
    if (!child->SubmitSeededTurn(std::move(plan.task), parent_id, std::move(task_switch))) {
        try {
            sessions->Terminate(child_id);
        } catch (const std::exception& e) {
            logger_.error("session {}: ending child {} after a refused task threw: {}", parent_id,
                          child_id, e.what());
        }
    }
    finisher->Started();
    logger_.info("session {}: continued child session {} (preset '{}')", parent_id, child_id,
                 plan.preset_key);

    ChildStart start;
    start.child_id = child_id;
    start.preset_key = plan.preset_key;
    return start;
}

std::optional<LaunchPlace> ChildSessions::PlaceOf(const std::string& session_id) const {
    SessionRegistry* const sessions = sessions_.load(std::memory_order_acquire);
    if (sessions != nullptr) {
        if (const auto live = sessions->Find(session_id)) {
            const SessionInfo& info = live->info();
            return LaunchPlace{info.root_session_id.empty() ? session_id : info.root_session_id,
                               info.depth};
        }
    }
    if (db_ == nullptr) return std::nullopt;
    std::optional<session::SessionSummary> row;
    try {
        row = db_->GetSession(session_id);
    } catch (const std::exception& e) {
        logger_.warn("reading session {}'s place failed: {}", session_id, e.what());
        return std::nullopt;
    }
    if (!row) return std::nullopt;
    return LaunchPlace{row->root_session_id.value_or(session_id), row->depth};
}

void ChildSessions::Terminate(const std::string& child_id) {
    SessionRegistry* const sessions = sessions_.load(std::memory_order_acquire);
    if (sessions == nullptr) return;
    // Children only: this service ends what it starts, never a session a
    // client owns.
    const std::shared_ptr<Session> child = sessions->Find(child_id);
    if (child == nullptr || child->info().depth == 0) return;
    // A failed teardown (its worker's join) is logged as at every other
    // ending here: the contract promises the caller a plain return.
    try {
        sessions->Terminate(child_id);
    } catch (const std::exception& e) {
        logger_.error("ending child {} threw: {}", child_id, e.what());
    } catch (...) {
        logger_.error("ending child {} threw a non-standard exception", child_id);
    }
}

}  // namespace minimal::agent

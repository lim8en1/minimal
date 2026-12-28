#include "minimal/agent/subagent_manager.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <string_view>
#include <utility>

#include "minimal/agent/policy.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/llm/turn_notices.hpp"

namespace minimal::agent {
namespace {

// What the parent sees of a finished child, whatever the mode. Cancelled and
// failed turns are errors with a reason; a natural stop with no text is an
// error too, because a silent empty result reads like success.
struct ChildResult {
    bool is_error;
    std::string text;
};

// A non-blocking child as a background task: "<preset>: <first line of the
// task>", cut to a row's width.
std::string TaskLabel(const std::string& preset_name, const std::string& task) {
    const std::string_view first_line = std::string_view(task).substr(0, task.find('\n'));
    std::string label = common::TruncateCodePoints(first_line, kSubagentTaskLabelChars);
    if (label.size() < first_line.size() || first_line.size() < task.size()) label += "...";
    return preset_name + ": " + label;
}

// How a finished non-blocking child reads as a task: cancelled (its parent's
// teardown, or its own tab) is killed; an error result failed.
tools::BackgroundTaskEvent::State TaskStateOf(const TurnResult& result, bool is_error) {
    if (result.stop_reason == llm::StopReason::Cancelled) {
        return tools::BackgroundTaskEvent::State::kKilled;
    }
    return is_error ? tools::BackgroundTaskEvent::State::kFailed
                    : tools::BackgroundTaskEvent::State::kCompleted;
}

ChildResult ResultOf(const TurnResult& result) {
    if (result.stop_reason == llm::StopReason::Cancelled) {
        return {true, "subagent was terminated before it finished"};
    }
    // The turn threw: say what went wrong and whether trying again can help,
    // so the parent can tell "spawn it again later" from "don't".
    if (result.error) {
        std::string text = "subagent failed: " + result.error->message + "\n";
        text += result.error->transient
                    ? "This is a transient provider error that outlasted its retries: the same "
                      "task may succeed if you spawn it again later."
                    : "This error is not transient: spawning the same task again will most "
                      "likely fail the same way.";
        return {true, std::move(text)};
    }
    // A child that ended its turn through a tool (a node preset's
    // submit_result / report_failure) has no final text: the tool's outcome is
    // its answer. A failure is an error the parent sees with its reason; a
    // result is the value itself.
    if (result.turn_failure) {
        return {true, "subagent reported that the task failed: " + *result.turn_failure};
    }
    if (result.turn_result) {
        // Submitted on its last round, after the notice asked for whatever it
        // had: a value, but maybe not a finished one.
        if (result.hit_max_turns) {
            return {false,
                    "[The subagent submitted this on its last tool round (max_turns), "
                    "when told to submit what it had; the result may be partial.]\n\n" +
                        result.turn_result->dump()};
        }
        return {false, result.turn_result->dump()};
    }
    // A plugin stopped it (a budget, a looping response): whatever text it
    // left is not an answer.
    // The guard's reason is written for the user (StreamStop/RoundStop) and
    // may point at the plugin's config; the child's own stream and the log
    // carry it. The parent model gets what it can do.
    if (result.stop_reason == llm::StopReason::Guarded) {
        return {true,
                "subagent was stopped before it finished, so it gave no answer -- spawn it "
                "again with a narrower task, or tell the user"};
    }
    // A child that used its whole budget answered on a final round -- with
    // tools off, or for a tool_choice preset with them on (agent_loop.cpp).
    // Text that rode a tool call on that round is narration, not an answer,
    // and the loop clears it, so text here is the wrap-up report. It is
    // delivered, not discarded -- a partial result is still a result -- but
    // labelled, so the parent does not take it for a finished task. No text
    // is an error.
    if (result.hit_max_turns) {
        if (result.final_text.empty()) {
            return {true, "subagent reached its max_turns limit without producing a result"};
        }
        return {false,
                "[The subagent used all of its tool rounds (max_turns) and wrote this on its "
                "final round; the work may be incomplete.]\n\n" +
                    result.final_text};
    }
    if (result.final_text.empty()) {
        // A paused child's one-turn life ended at the tool-call return; there
        // is no completed answer to hand the parent, but the reason is not a
        // failure -- say what happened rather than reading as an error state.
        if (result.stop_reason == llm::StopReason::Paused) {
            return {true, "subagent was paused before it produced a result"};
        }
        if (result.stop_reason == llm::StopReason::Unknown) {
            return {true, "subagent failed to produce a result"};
        }
        return {true, "subagent finished without producing any text"};
    }
    return {false, result.final_text};
}

}  // namespace

SubagentManager::SubagentManager(SessionRegistry& sessions, session::SessionDatabase& db,
                                  const AgentPresetRegistry& presets,
                                  std::int64_t max_concurrent_subagents,
                                  std::string default_subagent_model, common::Logger& logger,
                                  const tools::ToolSourceRegistry* tool_sources,
                                  std::shared_ptr<tools::PermissionAdvisor> advisor,
                                  bool advisor_inherit,
                                  std::chrono::milliseconds advisor_timeout,
                                  hooks::HookDispatcher* hooks)
    : sessions_(sessions),
      db_(db),
      presets_(presets),
      max_concurrent_subagents_(max_concurrent_subagents),
      default_subagent_model_(std::move(default_subagent_model)),
      logger_(logger),
      tool_sources_(tool_sources),
      advisor_(std::move(advisor)),
      advisor_inherit_(advisor_inherit),
      advisor_timeout_(advisor_timeout),
      hooks_(hooks) {}

SubagentOutcome SubagentManager::Spawn(const SubagentRequest& request,
                                        const tools::ToolContext& ctx) {
    const std::string parent_id = ctx.session_id;
    auto parent = sessions_.Find(parent_id);
    if (parent == nullptr) {
        return SubagentOutcome::Error("cannot spawn a subagent: the parent session is gone");
    }
    // Load-bearing for the permission ceilings, not just policy: a child's
    // ceiling is its parent's OWN policy (parent->policy() below), never the
    // parent's ceiling, so a grandchild would escape its grandparent's
    // limits. BuildChatRequest already hides the spawn tool from subagents;
    // this refuses the call if anything ever routes one here anyway.
    if (!parent->info().parent_session_id.empty()) {
        return SubagentOutcome::Error("a subagent cannot spawn subagents");
    }

    // Over-limit spawns are an error the model adapts to, not a queue it blocks
    // in -- a tool that hangs is a turn that never ends.
    //
    // Parallel dispatch made this check non-atomic: sibling spawns of one round
    // run concurrently, and a child is not yet countable in ChildCount when its
    // Spawn is still constructing it. The admission ticket below holds a place
    // from this check until CreateResolved has inserted the row, so every
    // concurrent checker sees either the ticket or the child, never neither.
    //
    // The ChildCount read is INSIDE limit_mu_, deliberately: read-then-check
    // splits admission into two unsynchronized halves, and a sibling whose read
    // landed before another's registry insert can then acquire the lock, find
    // the ticket already released, and admit a second child at the exact
    // boundary the ticket exists to protect. Lock order is limit_mu_ ->
    // registry mutex, one-directional: nothing holds the registry lock and then
    // calls into SubagentManager (the registry does not know this class
    // exists), so no reverse path can close a cycle.
    {
        std::lock_guard<std::mutex> lock(limit_mu_);
        const std::size_t live_children = sessions_.ChildCount(parent_id);
        // find(), not operator[]: this is a read-only check, and operator[]
        // inserts a default (0) entry for `parent_id` even when the limit is
        // about to refuse the spawn below -- on the refusal path, no
        // TicketGuard is ever constructed to release it, so that entry
        // leaked for the life of the process. Every distinct parent_id
        // (session ids are unique ULIDs, never reused) that ever hit the
        // limit once left one behind.
        std::int64_t starting = 0;
        if (const auto it = starting_children_.find(parent_id); it != starting_children_.end()) {
            starting = it->second;
        }
        if (static_cast<std::int64_t>(live_children) + starting >= max_concurrent_subagents_) {
            return SubagentOutcome::Error("subagent limit reached (" +
                                          std::to_string(max_concurrent_subagents_) +
                                          " concurrent); wait for one to finish");
        }
        ++starting_children_[parent_id];
    }
    struct TicketGuard {
        SubagentManager& self;
        const std::string& parent_id;
        bool released = false;
        // Explicit release once the child is countable in ChildCount: the
        // ticket's job is done, so its place is given back. The conservative
        // window the comment at the release site describes -- a concurrent
        // checker seeing both the child and the still-held ticket, and
        // refusing at the exact limit boundary -- exists only between the
        // registry insert and this call. Idempotent, so the destructor can
        // simply call it: an error path that never reached the release site
        // gives the place back here.
        void Release() {
            if (released) return;
            {
                std::lock_guard<std::mutex> lock(self.limit_mu_);
                auto it = self.starting_children_.find(parent_id);
                if (it != self.starting_children_.end() && --it->second <= 0) {
                    self.starting_children_.erase(it);
                }
            }
            released = true;
        }
        ~TicketGuard() { Release(); }
    } ticket{*this, parent_id};

    // The parent's own preset is the default, addressed by the name it was
    // resolved with -- not the frontmatter display name, which need not match.
    const std::string preset_name =
        request.agent_preset.empty() ? parent->info().agent_preset : request.agent_preset;

    // The parent's spawn allowlist (agents/*.md allowed_subagents) is the gate
    // the spawn tool's per-preset description and enum advertise: a name the
    // schema never offers is also a name the manager refuses, so neither
    // surface can drift from the enforcement. nullopt = unrestricted ("*"
    // expanded at resolve); an empty list never reaches here because the loop
    // withholds the tool -- reaching this check at all means the model named
    // a preset explicitly, which the error below names.
    // The EFFECTIVE preset (loop_), not the sticky Session::preset(): a per-turn
    // agent borrow narrows the parent for this turn, and a child must never be
    // handed the wider sticky allowlists.
    const auto& allowed_subagents = parent->loop().preset().allowed_subagents;
    if (allowed_subagents.has_value() &&
        std::find(allowed_subagents->begin(), allowed_subagents->end(), preset_name) ==
            allowed_subagents->end()) {
        return SubagentOutcome::Error("agent preset '" + preset_name +
                                      "' is not one this agent may spawn -- use one this "
                                      "tool's description lists");
    }

    // The child's model, by precedence: an explicit model on the spawn call
    // wins; then the parent session's /subagent-model choice; then the child
    // preset's own `model:` frontmatter; then settings.json's
    // default_subagent_model; and finally the parent's own model -- "same as
    // parent" -- which is the default this chain exists to express.
    std::optional<common::ModelRef> spawn_model = request.model;
    if (!spawn_model) spawn_model = parent->subagent_model_override();

    // A child that cannot be built: why is the operator's (a preset file's
    // error, providers.json and the models it defines), so it goes to the
    // log; the model reads what it asked for and what it can do instead
    // (docs/PLUGINS.md "What a tool tells the model").
    const auto cannot_start = [&](const std::string& why) {
        logger_.warn("session {}: cannot start a subagent with preset '{}'{}: {}", parent_id,
                     preset_name,
                     spawn_model ? " and model '" + spawn_model->str() + "'" : std::string(),
                     why);
        std::string text = "could not start a subagent with agent preset '" + preset_name + "'";
        if (request.model) text += " and model '" + request.model->str() + "'";
        // The failure may lie in what the model did not pass (the preset's
        // own model, the session's subagent model): retrying the same call
        // is not a way out, so the text offers the ones that are.
        text += " -- ";
        if (request.model) text += "omit `model` for the default, ";
        text += "use another preset this tool's description lists, or tell the user";
        return SubagentOutcome::Error(std::move(text));
    };

    AgentPreset child_preset;
    try {
        if (spawn_model.has_value()) {
            // Rides straight into Resolve() (not just into params.model_override
            // below) so an unresolvable settings default cannot fail the spawn
            // ahead of the explicit choice -- the same rescue CreateResolved's
            // own model_override plumbing needs.
            child_preset = presets_.Resolve(preset_name, parent->info().project_root,
                                            &parent->loop().preset(), spawn_model);
        } else {
            // Nothing more specific: the child inherits its parent's model,
            // unless its preset declares one. PresetDeclaresModel is a cheap
            // peek (path search + frontmatter parse, no provider/skill
            // resolution) so the branch below pays for exactly one real
            // Resolve() instead of resolving once with the fallback and
            // again without it whenever the preset turns out to declare its
            // own model.
            if (presets_.PresetDeclaresModel(preset_name, parent->info().project_root)) {
                child_preset = presets_.Resolve(preset_name, parent->info().project_root,
                                                &parent->loop().preset(), std::nullopt);
                spawn_model = std::nullopt;  // the preset's own choice stands
            } else {
                std::optional<common::ModelRef> fallback;
                if (!default_subagent_model_.empty()) {
                    if (auto ref = common::SplitModelRef(default_subagent_model_)) {
                        // Cached only, as the session start does: never a
                        // catalog fetch on the spawn path.
                        if (presets_.providers().ResolveCached(*ref) != nullptr) {
                            fallback = std::move(ref);
                        } else {
                            logger_.warn("settings default_subagent_model '{}' resolves to "
                                         "nothing in providers.json; behaving as unset",
                                         default_subagent_model_);
                        }
                    } else {
                        logger_.warn("settings default_subagent_model '{}' is not a "
                                     "<provider>/<model> reference; behaving as unset",
                                     default_subagent_model_);
                    }
                }
                if (!fallback) fallback = parent->loop().preset().model_ref;
                child_preset = presets_.Resolve(preset_name, parent->info().project_root,
                                                &parent->loop().preset(), fallback);
                spawn_model = std::move(fallback);
            }
        }
    } catch (const std::exception& e) {
        return cannot_start(e.what());
    }

    // --- Inheritance: a child is never more permissive than its parent -------
    //
    // The run mode is clamped here and carried as the child's override; the
    // policies travel as ceilings the child's ToolExecutor folds in at resolve
    // time; held grants are copied; allowed lists are intersected. The spawn
    // tool itself cannot reappear whatever the lists say -- BuildChatRequest
    // excludes it from any session with is_subagent set.
    child_preset.is_subagent = true;
    const std::string& prefix = presets_.SubagentPrefix();
    if (!prefix.empty()) {
        child_preset.system_prompt = prefix + "\n" + child_preset.system_prompt;
    }
    child_preset.tools =
        intersect_allowed(parent->loop().preset().tools, child_preset.tools);
    // Tools a plugin implied for the child's preset (a node's submit_result
    // and report_failure) are exempt from that clamp. They give the child no
    // reach into the world -- they only end its own turn, with a result or a
    // failure -- and a child that lost them could not end its task at all.
    // The parent's permission rules still bind them as a ceiling, like any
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
            const auto parent_members = parent->loop().preset().tool_sources.find(source);
            if (parent_members == parent->loop().preset().tool_sources.end()) continue;
            auto kept = intersect_allowed(parent_members->second, members);
            if (!kept.empty()) clamped.emplace(source, std::move(kept));
        }
        child_preset.tool_sources = std::move(clamped);
    }

    // A subagent whose preset requires a member that cannot come up DOES NOT
    // START: an error ToolResultBlock the parent model adapts to, before any
    // child row exists. Checked here, not in the child's construction, so the
    // failure names the MEMBER and lands as the spawn tool's result.
    for (const auto& [source_name, members] : child_preset.tool_sources) {
        const std::shared_ptr<tools::ToolSource> source =
            tool_sources_ != nullptr ? tool_sources_->Find(source_name) : nullptr;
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
                logger_.warn("session {}: subagent preset '{}' requires {} member '{}', which "
                             "is unavailable: {}",
                             parent_id, preset_name, source_name, member, error);
                return SubagentOutcome::Error("subagent preset '" + preset_name + "' needs '" +
                                              member +
                                              "', which is not available -- use another "
                                              "preset, or tell the user");
            }
        }
    }

    // The DATABASE mints the id, so the row exists before the Session does --
    // the same ordering SessionServiceImpl::CreateSession owns, with the same
    // rollback obligation below. The parent's row exists by construction, so
    // the parent_session_id foreign key holds.
    session::SessionSummary row;
    try {
        // No retention class: a subagent's transcript lives and goes with its
        // root's (see SessionLinks).
        session::SessionLinks links;
        links.origin = "subagent";
        row = db_.CreateSession(/*name=*/"", parent_id, parent->info().project_root.string(),
                                preset_name, std::nullopt, links);
    } catch (const std::exception& e) {
        // The store's error (sqlite's words, session ids) is the operator's.
        logger_.warn("session {}: could not record a subagent session: {}", parent_id, e.what());
        return SubagentOutcome::Error(
            "could not start a subagent: its session could not be recorded -- try again later, "
            "or tell the user");
    }

    SessionParams params;
    params.session_id = row.session_id;
    params.parent_session_id = parent_id;
    params.group_id = parent->group_id();
    params.agent_preset = preset_name;
    params.project_root = parent->info().project_root;
    params.run_mode_override = tools::clamp_run_mode(parent->run_mode(), child_preset.run_mode);
    params.seed_grants = parent->granted_keys();
    params.policy_ceiling = parent->policy();
    params.permission_models_ceiling = parent->permission_models();
    // The spawn's model decision rides model_override: CreateResolved's
    // ResolveModel honors it for children too, so an unresolvable ref fails
    // the spawn with a named error before the child's first call. nullopt
    // means the child preset's own declared model stands (nothing above it
    // fired). The parent's /subagent-model choice itself is deliberately not
    // inherited as child session state -- it is the parent's choice for ITS
    // children, consumed here at spawn time.
    params.model_override = spawn_model;
    // A subagent is part of its parent's run: the run's limits (round gates
    // keyed by the root, its plugin options) reach it unchanged.
    params.root_session_id = parent->root_session_id();
    params.run_options = parent->run_options();

    // Inheritance is OPT-IN for the advisor: the default child answers Ask
    // through its own wire checker -- the human -- even when the parent had an
    // advisor. With advisor_inherit set, the same SELECTION the top-level
    // producer records is recorded here; rpc::FinishSessionWiring composes it
    // against the CHILD's own channels when the registry funnel wires the
    // child. The ceilings above still bound what the child (advised or not)
    // may run.
    if (advisor_inherit_) {
        params.selected_advisor = advisor_;
        params.advisor_timeout = advisor_timeout_;
    }

    // The completion signal. Blocking waits on it here; non-blocking uses it on
    // the child's worker to queue the parent's injection. Fired on every exit
    // path of the child's single turn.
    auto completion = std::make_shared<std::promise<TurnResult>>();
    const std::string tool_use_id = ctx.tool_use_id;
    const std::string child_id = row.session_id;
    const bool blocking = request.blocking;
    std::shared_ptr<Session> parent_ref = parent;
    common::Logger& logger = logger_;
    // A non-blocking child is one of the parent's background tasks, reported
    // through the same lifecycle path background bash and python use
    // (ToolContext::emit_task_event: the wire, the parent's live-task count,
    // session observers -- the tasks plugin's index, so its view and
    // wait_tasks cover children with no special case). STARTED goes out once
    // the child exists, the terminal event when it finishes -- each at most
    // once, and no end for a task whose start was never reported (a child
    // torn down before its turn was submitted).
    std::function<void(const tools::BackgroundTaskEvent&)> emit_task_event;
    if (!blocking) emit_task_event = ctx.emit_task_event;
    enum TaskPhase : int { kNotStarted, kRunning, kEnded };
    auto task_phase = std::make_shared<std::atomic<int>>(kNotStarted);
    const auto task_event = [emit_task_event, child_id, tool_use_id,
                             label = TaskLabel(preset_name, request.task)](
                                tools::BackgroundTaskEvent::State state) {
        if (!emit_task_event) return;
        tools::BackgroundTaskEvent event;
        event.task_id = child_id;
        event.tool_use_id = tool_use_id;
        event.command = label;
        event.state = state;
        emit_task_event(event);
    };
    params.on_turn_finished = [completion, blocking, parent_ref, child_id, tool_use_id,
                               &logger, hooks = hooks_, task_event,
                               task_phase](const TurnResult& result) {
        completion->set_value(result);
        // The parent's classification, computed once: the hook below must not
        // call a submit_result child (EndTurn, no text) or a max_turns wrap-up
        // an error when the parent is told it succeeded.
        const ChildResult child_result = ResultOf(result);
        // core.subagent_completed: observe-only, fired from the child's
        // completion hook, which lands on EVERY exit path -- success, failure,
        // cancellation, teardown -- exactly the guarantee the blocking wait
        // already rests on. A hook watching subagent completions therefore
        // sees the same record a parent does.
        if (hooks != nullptr) {
            hooks->EmitAsync(hooks::kSubagentCompleted,
                             nlohmann::json{{"child_session_id", child_id},
                                            {"stop_reason", hooks::StopReasonName(result.stop_reason)},
                                            {"hit_max_turns", result.hit_max_turns},
                                            {"is_error", child_result.is_error}});
        }
        if (blocking) return;  // the waiter translates the result itself

        // Non-blocking: the spawn call already got its "started" ack, so the
        // result arrives at the parent's next turn boundary as a task-result
        // notification (see MakeTaskResultMessage), never a second tool_result.
        // The terminal event first, then the staged result -- the order
        // background bash and python keep (sidecar::TaskRegistry::Finish), so
        // a reader of the task's state never sees the result before its end.
        if (task_phase->exchange(kEnded) == kRunning) {
            task_event(TaskStateOf(result, child_result.is_error));
        }
        if (parent_ref->QueueInjectedMessage(
                llm::MakeTaskResultMessage(tool_use_id, child_result.is_error, child_result.text))) {
            logger.info("subagent {} finished ({}); result queued for its parent", child_id,
                        child_result.is_error ? "error" : "ok");
        } else {
            // QueueInjectedMessage refuses for two reasons: the parent is
            // terminating, or its injection staging queue (64) is full. Either
            // way the result goes nowhere; saying "queued" sent the next reader
            // of this log chasing a message that was dropped, and naming only
            // "terminating" misread a queue-full drop the same way.
            logger.warn("subagent {} finished ({}); parent refused injection "
                        "(terminating or queue full), result dropped",
                        child_id, child_result.is_error ? "error" : "ok");
        }
    };

    std::shared_ptr<Session> child;
    std::optional<int> child_turns;
    // The same test the loop runs (agent_loop.cpp): a preset that answers
    // through a tool keeps its tools on the last round.
    const bool answers_through_tool = child_preset.tool_choice != PresetToolChoice::Auto;
    try {
        // The preset's `steps` is a ceiling on the child's tool rounds: a spawn
        // request may lower it, never raise it (and an unbounded request under
        // a bounded preset inherits the bound). Computed before the move below.
        std::optional<int> turns = request.max_turns > 0
                                        ? std::optional<int>(request.max_turns)
                                        : std::nullopt;
        if (child_preset.steps.has_value() && *child_preset.steps > 0 &&
            (!turns.has_value() || *turns > *child_preset.steps)) {
            turns = *child_preset.steps;
        }
        child_turns = turns;
        child = sessions_.CreateResolved(std::move(params), std::move(child_preset),
                                         std::move(turns));
    } catch (const std::exception& e) {
        // Inserting first is what makes the database the id authority, but it
        // also means a construction failure would leave a message-less session
        // in the picker forever. Same rollback as SessionServiceImpl -- guarded
        // the same way: a delete failure here (locked/corrupt store) must not
        // replace the real construction error with the rollback's own, and
        // must not throw past this catch block into the tool-execution guard,
        // which would report "failed unexpectedly" instead of the actual
        // reason the spawn refused. The orphan stub row left behind on a
        // failed delete is inert (no messages, nothing else references it).
        try {
            db_.DeleteSession(row.session_id);
        } catch (const std::exception& rollback_error) {
            logger_.warn("session {}: spawn rollback delete failed: {}", row.session_id,
                         rollback_error.what());
        }
        return cannot_start(e.what());
    }
    // The child is countable in ChildCount from here; give the ticket's place
    // back. (Microscopically conservative: a concurrent checker between the
    // insert and this Release may see both the child and the ticket, and
    // refuse at the exact limit boundary -- the safe direction to err. Skipping
    // the decrement instead, as an earlier draft did, leaked the ticket on
    // every successful spawn: after max_concurrent_subagents successes -- even
    // sequential ones, all long finished -- every future spawn refused, the
    // count inflated permanently and the map growing monotonically.)
    ticket.Release();

    // Announce BEFORE the child produces anything: attaching to the child is a
    // client protocol obligation, and this event is what starts it. The child's
    // own events buffer in its queue until the client gets there.
    parent->EmitEvent(SessionEvent{SubagentStarted{child_id, request.task, blocking}});

    // core.subagent_started: observe-only, fired at the same moment as the
    // wire event above. The task text is the parent model's own formulation --
    // carried as payload data, deliberately not filterable.
    if (hooks_ != nullptr) {
        hooks_->EmitAsync(hooks::kSubagentStarted,
                          nlohmann::json{{"parent_session_id", parent_id},
                                         {"child_session_id", child_id},
                                         {"blocking", blocking},
                                         {"agent_preset", preset_name},
                                         {"task", request.task}});
    }

    // Before its turn is submitted: the child cannot finish before it starts.
    if (int phase = kNotStarted; !blocking && task_phase->compare_exchange_strong(phase, kRunning)) {
        task_event(tools::BackgroundTaskEvent::State::kStarted);
    }

    // The child's budget rides its first message: a child that cannot see its
    // limit cannot pace itself, and reaches its final round (agent_loop.cpp)
    // with half the task unexplored. The line says what that round allows: a
    // child told its last round has no tools would answer in prose where its
    // preset can only answer through the tool that submits.
    child->SubmitTurn(child_turns.has_value()
                          ? request.task + "\n\n(Budget: " + std::to_string(*child_turns) +
                                (*child_turns == 1 ? " round" : " rounds") +
                                (answers_through_tool
                                     ? ". On the last one, give your answer through the tool "
                                       "that submits it.)"
                                     : ". The last one runs without tools, for your answer.)")
                          : request.task);
    logger_.info("session {}: spawned {} subagent {} (preset '{}')", parent_id,
                 blocking ? "blocking" : "non-blocking", child_id, preset_name);

    if (!blocking) {
        SubagentOutcome outcome;
        outcome.kind = SubagentOutcome::Kind::kStarted;
        outcome.child_session_id = child_id;
        return outcome;
    }

    // Blocking: wait on the parent's worker -- the thread that is allowed to
    // block -- polling the parent's cancellation so a CancelTurn or a closing
    // client propagates into the child instead of being waited out. Terminating
    // the child is what unblocks this wait: its completion hook fires during
    // the teardown join, which is also why the loop can simply break and read
    // the future. The slice only bounds cancel latency (the future itself wakes
    // the wait on completion).
    auto future = completion->get_future();
    while (future.wait_for(common::kCancelPollSlice) != std::future_status::ready) {
        if (ctx.is_cancelled && ctx.is_cancelled()) {
            sessions_.Terminate(child_id);
            break;
        }
    }
    const ChildResult child_result = ResultOf(future.get());
    logger_.info("session {}: blocking subagent {} done ({})", parent_id, child_id,
                 child_result.is_error ? "error" : "ok");
    if (child_result.is_error) {
        return SubagentOutcome::Error(child_result.text);
    }
    SubagentOutcome outcome;
    outcome.kind = SubagentOutcome::Kind::kCompleted;
    outcome.child_session_id = child_id;
    outcome.final_text = std::move(child_result.text);
    return outcome;
}

}  // namespace minimal::agent

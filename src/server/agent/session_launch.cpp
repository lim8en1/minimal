#include "minimal/agent/session_launch.hpp"

#include "minimal/agent/round_gate.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <filesystem>
#include <utility>

#include "minimal/agent/session_groups.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/agent/unknown_selection.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/tools/permission_advisor.hpp"

namespace minimal::agent {
namespace {

using Code = LaunchError::Code;

// Shape-checked here so a malformed reference is INVALID_ARGUMENT rather than a
// precondition failure from deep inside session construction.
std::optional<common::ModelRef> RequestedModel(const std::string& raw) {
    if (raw.empty()) return std::nullopt;
    auto model = common::SplitModelRef(raw);
    if (!model) {
        throw LaunchError(Code::kInvalidArgument,
                          "model '" + raw + "' must be <provider>/<model>, e.g. local/qwen4",
                          /*of_selection=*/true);
    }
    return model;
}

// A preset or model resolution that failed: the request's own error when it
// names nothing the server can run AND the request named it (`--agent typo`
// is a usage error); a precondition otherwise -- a stored or default choice
// that no longer resolves, a preset file that does not parse, a provider kind
// no plugin registers.
Code ResolutionFailure(const std::exception& error, bool named_preset, bool named_model) {
    const auto* unknown = dynamic_cast<const UnknownSelection*>(&error);
    if (unknown == nullptr) return Code::kFailedPrecondition;
    const bool named =
        unknown->kind() == UnknownSelection::Kind::kAgentPreset ? named_preset : named_model;
    return named ? Code::kInvalidArgument : Code::kFailedPrecondition;
}

// "2026-12-27", local time: when a run record was pruned, for a refusal.
std::string LocalDate(std::int64_t unix_ms) {
    const std::time_t seconds = common::UnixMillisToTimeT(unix_ms);
    std::tm local{};
    localtime_r(&seconds, &local);
    char buffer[sizeof("YYYY-MM-DD")];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local);
    return buffer;
}

// Settings that are properties of the deployment, not of any stored row:
// applied the same on creation and on resume.
void ApplyDeploymentSettings(const LaunchContext& context, SessionParams& params) {
    params.wake_on_injection = context.settings.background_wake;
    params.pause_auto_resume_on_submit = context.settings.pause_auto_resume_on_submit;
}

// Records settings.json's configured permissions.advisor as a SELECTION on params;
// the session wiring step composes it. No advisor configured, or the named
// plugin not loaded (a runtime condition the sanity check warns about):
// nothing selected, and every prompt reaches the human.
void SelectAdvisor(const LaunchContext& context, SessionParams& params) {
    if (!context.settings.permissions.advisor || context.advisors == nullptr) return;
    params.selected_advisor = context.advisors->Find(*context.settings.permissions.advisor);
    params.advisor_threads = context.advisors->advisor_threads();
    params.advisor_timeout = std::chrono::milliseconds(context.settings.permissions.advisor_timeout_ms);
}

// Validates every selector and warms every named channel BEFORE the session
// exists: a typo in one of five selectors must refuse the start, not quietly
// deliver four of five signals, and a channel that cannot connect would
// otherwise look exactly like "connected but no signals ever arrive".
void ApplySignals(const LaunchContext& context, const std::vector<std::string>& signals,
                  SessionParams& params) {
    if (signals.empty()) return;
    if (context.signal_router == nullptr) {
        throw LaunchError(Code::kInvalidArgument,
                          "signals requested but this server does not offer them");
    }
    std::vector<std::string> channels;
    for (const auto& selector : signals) {
        std::string error;
        std::string channel;
        if (!context.signal_router->CheckSelector(selector, error, &channel)) {
            throw LaunchError(Code::kInvalidArgument, error);
        }
        // The router asks the channel's producer to come up. The internal
        // source has nothing to warm, and a channel registered without a
        // producer (a test host) stays structural-only.
        std::string connect_error;
        if (!context.signal_router->EnsureChannelAlive(channel, connect_error)) {
            throw LaunchError(Code::kFailedPrecondition, "signal channel '" + channel +
                                                             "' is not available: " +
                                                             connect_error);
        }
        if (std::find(channels.begin(), channels.end(), channel) == channels.end()) {
            channels.push_back(channel);
        }
    }
    // A subscribed session exists to react to signals: it wakes on injection,
    // whatever background_wake says about subagent completions.
    params.wake_on_injection = true;
    params.signal_context = context.signal_router->SignalContextFor(signals);
    // Staged, not acted on: SessionRegistry registers the subscriptions
    // atomically with the session becoming findable.
    params.signal_router = context.signal_router;
    params.signal_selectors = signals;
}

// project_root is the confinement boundary and bash's initial cwd, so a bad
// value fails fast with a reason rather than surfacing later as confusing tool
// errors. faccessat with AT_EACCESS, not access(2): the answer must be for the
// server's EFFECTIVE uid.
void ValidateProjectRoot(const std::filesystem::path& root) {
    if (root.empty()) {
        // Client-supplied and per-session: defaulting it server-side would
        // silently point the agent at the server's own cwd.
        throw LaunchError(Code::kInvalidArgument, "project_root is required");
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) {
        throw LaunchError(Code::kFailedPrecondition,
                          "project_root is not an existing directory: " + root.string());
    }
    if (::faccessat(AT_FDCWD, root.c_str(), W_OK, AT_EACCESS) != 0) {
        throw LaunchError(Code::kFailedPrecondition,
                          "project_root is not writable: " + root.string());
    }
}

// A store read that throws (locked database, I/O error, corruption) is an
// INTERNAL failure, never "no such session".
std::optional<session::SessionSummary> ReadRow(const LaunchContext& context,
                                               const std::string& session_id) {
    try {
        return context.db.GetSession(session_id);
    } catch (const std::exception& e) {
        throw LaunchError(Code::kInternal, e.what());
    }
}

// The run's plugin options: its group's (group create --plugin-option, group
// options), then its own on top, key by key -- an explicit option for the same
// PLUGIN.KEY wins. The group's are checked again here, not only when set: a
// plugin disabled since would otherwise leave a limit the group asked for
// silently unapplied.
void ApplyPluginOptions(const LaunchContext& context,
                        const std::map<std::string, std::string>& options,
                        const session::GroupRecord* group, SessionParams& params) {
    nlohmann::json merged = nlohmann::json::object();
    if (group != nullptr && group->plugin_options.is_object()) {
        for (const auto& [plugin, keys] : group->plugin_options.items()) {
            if (context.round_gates == nullptr || context.round_gates->CountOwnedBy(plugin) == 0) {
                throw LaunchError(Code::kFailedPrecondition,
                                  "group '" + group->name + "' sets options for '" + plugin +
                                      "', and no loaded plugin of that name takes run options; "
                                      "remove them with `minimal group options " + group->name +
                                      " --unset " + plugin + ".KEY`");
            }
        }
        merged = group->plugin_options;
    }
    session::MergePluginOptions(merged, ParsePluginOptions(context.round_gates, options));
    for (auto& [plugin, keys] : merged.items()) params.run_options[plugin] = std::move(keys);
}

// CreateSessionRequest.max_steps: 0 leaves the preset's `steps` in charge.
void ApplyMaxSteps(int max_steps, SessionParams& params) {
    if (max_steps < 0) {
        throw LaunchError(LaunchError::Code::kInvalidArgument,
                          "max_steps must not be negative, got " + std::to_string(max_steps));
    }
    if (max_steps > 0) params.max_steps = max_steps;
}

// The run group a new session joins, created first for a `new:` reference.
// `created` is set when this call made it (the caller rolls it back if the
// session then fails).
std::optional<session::GroupRecord> JoinGroup(const LaunchContext& context,
                                              const LaunchRequest& request,
                                              const std::string& agent_preset,
                                              const std::string& project_root,
                                              const std::optional<std::string>& flag_class,
                                              bool& created) {
    created = false;
    if (request.group.empty()) return std::nullopt;
    std::string error;
    std::optional<session::GroupRecord> group;
    try {
        if (IsNewGroupSpec(request.group)) {
            session::NewGroup base;
            if (!request.launched_by_session_id.empty()) {
                base.launched_by_session_id = request.launched_by_session_id;
            }
            // The creating run's explicit class becomes the group's: the
            // members that join later without a flag follow it.
            base.retention_class = flag_class;
            group = CreateGroupFromSpec(context.db, request.group, project_root, agent_preset,
                                        std::move(base), error, &created);
        } else {
            group = ResolveGroupRef(context.db, request.group, project_root, error);
        }
    } catch (const std::exception& e) {
        throw LaunchError(Code::kInternal, e.what());
    }
    if (!group) throw LaunchError(Code::kInvalidArgument, error);
    if (group->deleted_at_unix_ms) {
        throw LaunchError(Code::kFailedPrecondition,
                          "group '" + group->name + "' was deleted; start a new one");
    }
    return group;
}

// Retention precedence: the flag, then the preset (global presets only), then
// the group's class, then retention_defaults by how the session started. An
// unknown class from a flag or a preset refuses the start -- a typo must not
// silently keep (or expire) a session. `notice` is set when a project-local
// preset's class was ignored.
void ResolveRetention(const LaunchContext& context, const LaunchRequest& request,
                      const std::string& agent_preset, const std::string& project_root,
                      const std::optional<session::GroupRecord>& group,
                      session::SessionLinks& links, std::string& notice) {
    const config::RetentionSettings& retention = context.settings.sessions.retention;
    if (!request.retention_class.empty()) {
        if (!retention.Defines(request.retention_class)) {
            throw LaunchError(Code::kInvalidArgument,
                              "unknown retention class '" + request.retention_class +
                                  "'; defined are " + retention.Describe());
        }
        links.retention_class = request.retention_class;
        links.retention_source = "flag";
        return;
    }
    agent::AgentPresetRegistry::DeclaredRetention declared;
    try {
        declared = context.sessions.presets().PresetRetention(agent_preset, project_root);
    } catch (...) {
        // An unknown preset is Create's own error to report, with its own
        // words, once construction resolves it (any throw: construction
        // meets the same preset again).
    }
    if (!declared.retention_class.empty()) {
        if (declared.from_project) {
            notice = "this project's agent preset '" + agent_preset + "' sets retention '" +
                     declared.retention_class +
                     "', which is ignored: only your own presets decide how long sessions are kept";
        } else if (!retention.Defines(declared.retention_class)) {
            // The preset's own flaw: a remembered one falls back (of_selection).
            throw LaunchError(Code::kFailedPrecondition,
                              "agent preset '" + agent_preset + "' names unknown retention class '" +
                                  declared.retention_class + "'; settings.json defines " +
                                  retention.Describe(),
                              /*of_selection=*/true);
        } else {
            links.retention_class = declared.retention_class;
            links.retention_source = "preset";
            return;
        }
    }
    if (group && group->retention_class) {
        links.retention_class = group->retention_class;
        links.retention_source = "group";
        return;
    }
    links.retention_class = !request.launched_by_session_id.empty() ? retention.launched_default
                            : request.origin == "headless"           ? retention.headless_default
                                                                     : retention.interactive_default;
    links.retention_source = "default";
}

session::SessionSummary Create(const LaunchContext& context, const LaunchRequest& request) {
    SessionParams params;
    // Passed through EMPTY when the client sent nothing, never defaulted to a
    // placeholder: the database names an unnamed session from its first user
    // message, guarded by `name = ''`, and a placeholder would satisfy that
    // guard and permanently suppress the default naming.
    params.name = request.name;
    params.project_root = request.project_root;
    // First: the preset default below resolves against the root, so a
    // missing or bad one would surface as "no agent preset chosen".
    ValidateProjectRoot(params.project_root);
    // No preset named: settings.json default_agent_preset when it resolves,
    // else the only one there is; several and no usable setting, the user
    // picks.
    // Both read the preset directories: a failure there is reported as a
    // LaunchError like every other (the header's contract).
    const auto read_presets = [&](const auto& read) {
        try {
            return read();
        } catch (const std::exception& e) {
            throw LaunchError(Code::kInternal, e.what());
        } catch (...) {
            throw LaunchError(Code::kInternal, "reading the agent presets threw a non-standard "
                                               "exception");
        }
    };
    params.agent_preset =
        request.agent_preset.empty() ? read_presets([&] {
            return context.sessions.presets().DefaultAgentPreset(params.project_root).value_or("");
        })
                                     : request.agent_preset;
    // Unset means "the client did not ask": the run-mode default is applied
    // with the rest of the permission settings, in AgentPresetRegistry.
    params.run_mode_override = request.run_mode;
    ApplyDeploymentSettings(context, params);
    params.model_override = RequestedModel(request.model);

    if (params.agent_preset.empty()) {
        const std::string available = read_presets(
            [&] { return context.sessions.presets().DescribeAgentPresets(params.project_root); });
        throw LaunchError(Code::kFailedPrecondition,
                          "no agent preset chosen: available are " + available +
                              " -- pick one (/agent, --agent) or set settings.json "
                              "default_agent_preset");
    }

    // The launch link must name a real session: a stale one is the client's
    // to drop (it says so), not the server's to store.
    session::SessionLinks links;
    links.origin = request.origin == "headless" ? "headless" : "interactive";
    if (!request.launched_by_session_id.empty()) {
        bool known = false;
        try {
            known = context.db.SessionExists(request.launched_by_session_id);
        } catch (const std::exception& e) {
            throw LaunchError(Code::kInternal, e.what());
        }
        if (!known) {
            throw LaunchError(Code::kInvalidArgument,
                              "no session " + request.launched_by_session_id + " to link to");
        }
        links.launched_by_session_id = request.launched_by_session_id;
    }
    const std::string project_root = params.project_root.string();
    std::optional<std::string> flag_class;
    if (!request.retention_class.empty()) flag_class = request.retention_class;
    std::string retention_notice;
    bool group_created = false;
    // Checked before a `new:` group is made, so a typo'd class leaves no
    // empty group behind.
    if (flag_class && !context.settings.sessions.retention.Defines(*flag_class)) {
        throw LaunchError(Code::kInvalidArgument,
                          "unknown retention class '" + *flag_class + "'; defined are " +
                              context.settings.sessions.retention.Describe());
    }
    const auto group = JoinGroup(context, request, params.agent_preset, project_root, flag_class,
                                 group_created);
    const auto rollback_group = [&] {
        if (!group_created) return;
        try {
            context.db.DeleteEmptyGroup(group->group_id);
        } catch (const std::exception& e) {
            context.logger.warn("CreateSession: removing the unused group failed: {}", e.what());
        }
    };
    try {
        ResolveRetention(context, request, params.agent_preset, project_root, group, links,
                         retention_notice);
    } catch (...) {
        rollback_group();
        throw;
    }
    if (group) links.group_id = group->group_id;

    // The DATABASE mints the id, so the row exists before the Session does:
    // it is the only party that can guarantee uniqueness across restarts, and
    // the transcript must be attributable to a row from its first append.
    session::SessionSummary row;
    try {
        row = context.db.CreateSession(
            params.name, project_root, params.agent_preset,
            params.model_override ? std::optional<std::string>(params.model_override->str())
                                  : std::nullopt,
            links);
    } catch (const std::exception& e) {
        rollback_group();
        context.logger.warn("CreateSession: could not record session: {}", e.what());
        throw LaunchError(Code::kInternal, e.what());
    }
    params.session_id = row.session_id;
    params.launched_by_session_id = request.launched_by_session_id;
    if (group) params.group_id = group->group_id;

    // Every later failure rolls the just-minted row back: inserting first is
    // what makes the id authoritative, but a message-less session must not sit
    // in the picker forever. A rollback failure is logged, never allowed to
    // shadow the error that caused it.
    const auto rollback = [&](const char* what) {
        try {
            context.db.DeleteSession(row.session_id, /*include_launched=*/false);
        } catch (const std::exception& e) {
            context.logger.warn("CreateSession: rollback after {} failed: {}", what, e.what());
        }
        rollback_group();
    };

    // Every throw, not just a LaunchError: a signal producer's channel check
    // and the advisor selection run code that may throw anything, and the row
    // must not outlive the request either way.
    // A LaunchError is the request's refusal and goes out as it is; anything
    // else is reported as one too (the header's contract: callers map only
    // LaunchError).
    try {
        SelectAdvisor(context, params);
        ApplySignals(context, request.signals, params);
        ApplyMaxSteps(request.max_steps, params);
        ApplyPluginOptions(context, request.plugin_options, group ? &*group : nullptr, params);
    } catch (const LaunchError&) {
        rollback("request refusal");
        throw;
    } catch (const std::exception& e) {
        rollback("request refusal");
        throw LaunchError(Code::kInternal, e.what());
    } catch (...) {
        rollback("request refusal");
        throw LaunchError(Code::kInternal, "preparing the session threw a non-standard exception");
    }

    // A launched run's generation, on the session from its construction: an
    // end said before the announcement below is this launch's.
    const std::uint64_t generation =
        request.launched_by_session_id.empty() ? 0 : context.sessions.NextLaunchGeneration();
    params.launch_generation = generation;
    std::shared_ptr<Session> session;
    try {
        session = context.sessions.Create(std::move(params));
    } catch (const std::exception& e) {
        // Preset and provider problems are configuration errors the operator
        // has to see and fix, so they come back with their reason attached.
        rollback("construction failure");
        context.logger.warn("CreateSession failed: {}", e.what());
        throw LaunchError(
            ResolutionFailure(e, !request.agent_preset.empty(), !request.model.empty()), e.what(),
            /*of_selection=*/true);
    } catch (...) {
        rollback("construction failure");
        context.logger.warn("CreateSession failed: a non-standard exception");
        throw LaunchError(Code::kInternal, "session construction threw a non-standard exception");
    }
    if (!retention_notice.empty()) {
        context.logger.warn("session {}: {}", row.session_id, retention_notice);
        session->EmitOrWarn(SessionEvent{SessionNotice{retention_notice}}, "retention notice");
    }
    // A run a session's process launched: its launcher's stream hears of it
    // (a jsonl consumer sees the line). Not owned -- the run has a client of
    // its own -- so no client attaches it on this event.
    if (!request.launched_by_session_id.empty()) {
        SessionLaunched launched;
        launched.session_id = row.session_id;
        launched.launched_by_session_id = request.launched_by_session_id;
        launched.title = row.name;
        launched.agent_preset = row.agent_preset;
        launched.generation = generation;
        context.sessions.AnnounceToLaunchers(session->info(), SessionEvent{std::move(launched)});
    }
    return row;
}

session::SessionSummary Resume(const LaunchContext& context, const LaunchRequest& request) {
    // The stored row governs name and project_root: a resumed session keeps
    // the identity and confinement boundary it was created with. Rejecting a
    // conflicting field beats silently ignoring it. run_mode is a property of
    // the CLIENT, not the session. agent_preset and model are choices the
    // resume may make: a session whose stored preset was since deleted is
    // otherwise unopenable, its transcript stranded.
    if (!request.name.empty() || !request.project_root.empty()) {
        throw LaunchError(Code::kInvalidArgument,
                          "resume cannot change a session's name or project_root; the stored "
                          "session keeps both");
    }
    const auto stored = ReadRow(context, request.session_id);
    if (!stored) {
        throw LaunchError(Code::kNotFound, "no such session: " + request.session_id);
    }
    // A run record: the row is there, the transcript is not.
    if (stored->pruned_at_unix_ms) {
        throw LaunchError(Code::kFailedPrecondition,
                          "session " + request.session_id + "'s transcript was pruned on " +
                              LocalDate(*stored->pruned_at_unix_ms) +
                              "; only its run record is left");
    }
    // --group on a resume: membership is single and never moves. Already a
    // member is a no-op; a member of another group is the caller's mistake;
    // a session in no group joins (as `minimal group add` would). The class
    // is never changed by a resume -- a joining session adopts the group's
    // only when its own came from the origin default (AddToGroup's rule).
    // Creation-only fields are refused on a resume, like name/project_root:
    // a resumed session keeps the link and class it was created with.
    if (!request.launched_by_session_id.empty() || !request.retention_class.empty()) {
        throw LaunchError(Code::kInvalidArgument,
                          "resume cannot change a session's launch link or retention class; "
                          "change the class with UpdateSession");
    }
    std::string group_id = stored->group_id.value_or("");
    bool join_group = false;
    // The group whose plugin options the run inherits: the one it joins, or
    // the one it is in.
    std::optional<session::GroupRecord> group_record;
    if (!request.group.empty()) {
        if (IsNewGroupSpec(request.group)) {
            throw LaunchError(Code::kInvalidArgument,
                              "a resumed session can only join an existing group, not create "
                              "one ('" + request.group + "')");
        }
        // AddToGroup's rule, checked before the session is opened under a
        // group it could never join.
        if (stored->root_session_id) {
            throw LaunchError(Code::kFailedPrecondition,
                              "session " + request.session_id +
                                  " is a child session; only a top-level session joins a group");
        }
        std::string error;
        std::optional<session::GroupRecord> group;
        try {
            group = ResolveGroupRef(context.db, request.group, stored->project_root, error);
        } catch (const std::exception& e) {
            throw LaunchError(Code::kInternal, e.what());
        }
        if (!group) throw LaunchError(Code::kInvalidArgument, error);
        if (group->deleted_at_unix_ms) {
            throw LaunchError(Code::kFailedPrecondition,
                              "group '" + group->name + "' was deleted");
        }
        if (stored->group_id && *stored->group_id != group->group_id) {
            throw LaunchError(Code::kInvalidArgument,
                              "session " + request.session_id + " is in another group (" +
                                  (stored->group_name.empty() ? *stored->group_id
                                                              : stored->group_name) +
                                  "); a session belongs to one group");
        }
        // Joined only once the resume has succeeded: a refusal below (a bad
        // model, the session already open) must leave the row as it was.
        join_group = !stored->group_id.has_value();
        group_id = group->group_id;
        group_record = std::move(group);
    } else if (!group_id.empty()) {
        try {
            group_record = context.db.GetGroup(group_id);
        } catch (const std::exception& e) {
            throw LaunchError(Code::kInternal, e.what());
        }
        // A deleted group's options are no longer anyone's to inherit, nor
        // its id anyone's to run under: group lookups treat it as absent.
        if (group_record && group_record->deleted_at_unix_ms) {
            group_record.reset();
            group_id.clear();
        }
    }

    SessionParams params;
    params.session_id = stored->session_id;
    // Its place, as stored: a resumed child is still its launcher's run, at
    // its depth in its unit -- the depth limit holds across a resume.
    params.launched_by_session_id = stored->launched_by_session_id.value_or("");
    params.root_session_id = stored->root_session_id.value_or("");
    params.depth = stored->depth;
    // A child's prefix, by the name its row keeps: read again from disk
    // (below), so a resumed child starts with the prompt as it is now.
    params.system_prefix_prompt = stored->system_prefix_prompt;
    params.name = stored->name;
    params.agent_preset = request.agent_preset.empty() ? stored->agent_preset : request.agent_preset;
    params.project_root = stored->project_root;
    params.run_mode_override = request.run_mode;
    params.resume = true;
    params.group_id = group_id;
    // A child carries its unit's group, as one started under its launcher
    // does (ChildSessions): its row records none of its own.
    // And that group's plugin options, as a started child gets them (its
    // parent's run options carry the group's): resolved from the top's group,
    // since its own row names none.
    if (params.group_id.empty() && stored->root_session_id) {
        try {
            if (const auto top = context.db.GetSession(*stored->root_session_id)) {
                params.group_id = top->group_id.value_or("");
            }
            if (!params.group_id.empty() && !group_record) {
                group_record = context.db.GetGroup(params.group_id);
                if (group_record && group_record->deleted_at_unix_ms) {
                    group_record.reset();
                    params.group_id.clear();
                }
            }
        } catch (const std::exception& e) {
            throw LaunchError(Code::kInternal, e.what());
        }
    }
    // Not the preset this resume may name: a turn under the one the session
    // last ran continues its task, a turn under another starts one.
    params.last_turn_preset = stored->agent_preset;
    ApplyDeploymentSettings(context, params);
    if (request.child) params.withheld_tools = request.child->withheld_tools;
    // A model named on THIS request outranks the stored one; with none, the
    // model the session was created (or last /model-ed) with is restored, so
    // a restart never silently reverts to the preset default.
    const auto request_model = RequestedModel(request.model);
    params.model_override = request_model;
    if (!params.model_override && stored->model) {
        params.model_override = common::SplitModelRef(*stored->model);
        // Not a refusal -- the transcript must stay openable -- but never a
        // silent switch to the preset's model either.
        if (!params.model_override) {
            // A child falls back to its preset's model when it names one, a
            // top-level session to the default (Resolve's for_child).
            context.logger.warn("resume of session {}: stored model '{}' is not a model "
                                "reference; running on {}",
                                stored->session_id, *stored->model,
                                stored->depth > 0 ? "the preset's model (else the default)"
                                                  : "the default model");
        }
    }
    // Signals on resume follow the creation rules; never persisted from the
    // previous stream. Same for the step ceiling. Plugin and producer code
    // runs here: whatever it throws leaves as a LaunchError, as on Create.
    try {
        if (!request.child || request.child->advisor) SelectAdvisor(context, params);
        ApplySignals(context, request.signals, params);
        ApplyMaxSteps(request.max_steps, params);
        ApplyPluginOptions(context, request.plugin_options,
                           group_record ? &*group_record : nullptr, params);
    } catch (const LaunchError&) {
        throw;
    } catch (const std::exception& e) {
        throw LaunchError(Code::kInternal, e.what());
    } catch (...) {
        throw LaunchError(Code::kInternal, "preparing the session threw a non-standard exception");
    }
    if (request.child) {
        if (params.group_id.empty()) params.group_id = request.child->group_id;
        for (const auto& [plugin, keys] : request.child->run_options.items()) {
            params.run_options[plugin] = keys;
        }
    }

    // The preset, model and provider this resume will run, resolved now: a
    // refusal of any (a preset since deleted, a model it cannot name, a
    // provider kind no plugin registers) must come before the release below,
    // which closes the session it would reopen. The preset resolved here is
    // the one the session is built from (CreateResolved, below): resolved
    // again after the release, a preset edited in between would refuse only
    // once the open session was already closed. The provider comes from the
    // shared instance cache this fills.
    std::optional<AgentPreset> preset;
    try {
        ProviderResolver& resolver = context.sessions.resolver();
        // A child (depth > 0) resolves as one, as Create resolves it.
        preset = context.sessions.presets().Resolve(params.agent_preset, params.project_root,
                                                    /*for_child=*/params.depth > 0,
                                                    params.model_override);
        (void)resolver.Acquire(resolver.ResolveModel(*preset, params.model_override));
        // A child's prefix too: an unreadable prompt refuses here, not after
        // the release has closed the session it would reopen.
        if (!params.system_prefix_prompt.empty()) {
            params.system_prefix =
                context.sessions.presets().LoadPrefixPrompt(params.system_prefix_prompt);
        }
    } catch (const std::exception& e) {
        context.logger.warn("resume of session {} refused: {}", stored->session_id, e.what());
        throw LaunchError(
            ResolutionFailure(e, !request.agent_preset.empty(), request_model.has_value()),
            e.what());
    } catch (...) {
        context.logger.warn("resume of session {} refused: a non-standard exception",
                            stored->session_id);
        throw LaunchError(Code::kInternal, "resolving the session threw a non-standard exception");
    }

    // Two live Sessions on one transcript would interleave appends. An open
    // session nobody is attached to and that has nothing in flight is closed
    // first (a finished headless run leaves exactly that); an attached or busy
    // one is attached to, not resumed. Last before Create: every refusal
    // above must leave a live session running, not report an error after
    // closing it.
    // A teardown that throws (a failed join) is reported as a LaunchError
    // like every refusal here: Reopen and the RPC layer map only those.
    bool released = false;
    try {
        released = context.sessions.ReleaseForResume(stored->session_id);
    } catch (const std::exception& e) {
        context.logger.warn("resume of session {}: closing the open session threw: {}",
                            stored->session_id, e.what());
        throw LaunchError(Code::kInternal, e.what());
    } catch (...) {
        context.logger.warn("resume of session {}: closing the open session threw",
                            stored->session_id);
        throw LaunchError(Code::kInternal, "closing the open session threw");
    }
    if (!released) {
        throw LaunchError(Code::kAlreadyExists,
                          "session '" + stored->session_id +
                              "' is already open (attached or busy); attach to it instead");
    }

    try {
        // Loads the stored transcript, repairs a torn tool-call tail if there
        // is one, and starts the session. The operator's step ceiling
        // replaces the preset's, as Create applies it.
        const std::optional<int> max_steps = params.max_steps;
        context.sessions.CreateResolved(std::move(params), std::move(*preset), max_steps);
    } catch (const SessionAlreadyOpen& e) {
        // The loser of a race between two resumes: the same condition the
        // pre-check above reports, so the same status.
        context.sessions.CancelResumeHandoff(stored->session_id);
        context.logger.warn("resume of session {} lost the open race", stored->session_id);
        throw LaunchError(Code::kAlreadyExists, e.what());
    } catch (const std::exception& e) {
        context.sessions.CancelResumeHandoff(stored->session_id);
        // NO ROLLBACK: the row is the user's existing session. The failure
        // (the stored preset no longer resolves, its provider kind is gone) is
        // reported and the transcript survives; a resume naming another
        // preset (or model) is the way back in.
        context.logger.warn("resume of session {} failed: {}", stored->session_id, e.what());
        throw LaunchError(
            ResolutionFailure(e, !request.agent_preset.empty(), request_model.has_value()),
            e.what());
    } catch (...) {
        context.sessions.CancelResumeHandoff(stored->session_id);
        context.logger.warn("resume of session {} failed: a non-standard exception",
                            stored->session_id);
        throw LaunchError(Code::kInternal, "session construction threw a non-standard exception");
    }

    if (join_group) {
        std::vector<std::string> refusals;
        std::string failure;
        // A refusal is the request's (the group went away); a store fault is
        // the server's. Either way the session is closed, never left running
        // outside the group it was resumed into.
        Code code = Code::kFailedPrecondition;
        try {
            if (!context.db.AddToGroup(group_id, {stored->session_id}, refusals)) {
                failure = refusals.empty() ? std::string("cannot join the group") : refusals.front();
            }
        } catch (const std::exception& e) {
            failure = e.what();
            code = Code::kInternal;
        } catch (...) {
            failure = "joining the group threw a non-standard exception";
            code = Code::kInternal;
        }
        if (!failure.empty()) {
            // The group went away (deleted) between the check and now: the
            // session must not run as a member of nothing. A teardown that
            // throws must not replace the refusal with its own error.
            try {
                context.sessions.Terminate(stored->session_id);
            } catch (const std::exception& e) {
                context.logger.warn("resume of session {}: closing it threw: {}",
                                    stored->session_id, e.what());
            } catch (...) {
                context.logger.warn("resume of session {}: closing it threw", stored->session_id);
            }
            throw LaunchError(code, failure);
        }
    }

    // The request's model and preset now govern; make the row say so, so the
    // NEXT resume that names neither keeps these choices. Only after
    // construction succeeded, and best-effort like the runtime persistence.
    if (request_model) {
        try {
            context.db.UpdateSessionModel(stored->session_id, request_model->str());
        } catch (const std::exception& e) {
            context.logger.warn("resume of session {}: persisting model override failed: {}",
                                stored->session_id, e.what());
        }
    }
    if (!request.agent_preset.empty() && request.agent_preset != stored->agent_preset) {
        try {
            context.db.UpdateSessionAgentPreset(stored->session_id, request.agent_preset);
        } catch (const std::exception& e) {
            context.logger.warn("resume of session {}: persisting agent preset failed: {}",
                                stored->session_id, e.what());
        }
    }

    // Re-read: resume may have appended a repair message, and the caller
    // reports the current message_count.
    const auto fresh = ReadRow(context, stored->session_id);
    if (!fresh) {
        throw LaunchError(Code::kInternal,
                          "session row vanished during resume: " + stored->session_id);
    }
    return *fresh;
}

}  // namespace

nlohmann::json ParsePluginOptions(const RoundGateRegistry* round_gates,
                                  const std::map<std::string, std::string>& options,
                                  bool allow_null) {
    nlohmann::json parsed = nlohmann::json::object();
    for (const auto& [plugin, text] : options) {
        nlohmann::json value = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (!value.is_object()) {
            throw LaunchError(Code::kInvalidArgument,
                              "plugin option for '" + plugin + "' is not a JSON object: " + text);
        }
        // Names nothing, so asks nothing of a reader: left out alike on a run,
        // a group's creation and a group change.
        if (value.empty()) continue;
        // Removing keys reads nothing, so it needs no reader: a group's option
        // for a plugin since disabled must stay removable.
        const bool removes_only =
            allow_null && std::all_of(value.begin(), value.end(),
                                      [](const nlohmann::json& option) { return option.is_null(); });
        if (!removes_only &&
            (round_gates == nullptr || round_gates->CountOwnedBy(plugin) == 0)) {
            throw LaunchError(Code::kInvalidArgument,
                              "plugin option for '" + plugin +
                                  "': no loaded plugin of that name takes run options");
        }
        for (const auto& [key, option] : value.items()) {
            if (key.empty()) {
                throw LaunchError(Code::kInvalidArgument,
                                  "plugin option for '" + plugin + "' has an empty key");
            }
            if (option.is_null() && !allow_null) {
                throw LaunchError(Code::kInvalidArgument, "plugin option " + plugin + "." + key +
                                                              " is null; give it a value");
            }
        }
        parsed[plugin] = std::move(value);
    }
    return parsed;
}

session::SessionSummary Launch(const LaunchContext& context, const LaunchRequest& request) {
    return request.session_id.empty() ? Create(context, request) : Resume(context, request);
}

session::SessionSummary Fork(const LaunchContext& context, const ForkRequest& request) {
    if (request.source_session_id.empty()) {
        throw LaunchError(Code::kInvalidArgument, "source_session_id is required");
    }
    // Shape-checked here, not at the worker, so a malformed ref never
    // survives to the queue.
    std::optional<common::ModelRef> model;
    if (!request.model.empty()) {
        model = common::SplitModelRef(request.model);
        if (!model) {
            throw LaunchError(Code::kInvalidArgument, "model must be \"<provider>/<model>\" (got \"" +
                                                          request.model + "\")");
        }
    }
    std::optional<std::string> agent_preset;
    if (!request.agent_preset.empty()) agent_preset = request.agent_preset;
    // No such source is NOT_FOUND, as on Resume: the store's own refusal
    // below is a plain error, which reads as a precondition. A delete racing
    // this check still gets that refusal, as any other concurrent change.
    if (!ReadRow(context, request.source_session_id)) {
        throw LaunchError(Code::kNotFound, "no such session: " + request.source_session_id);
    }

    std::shared_ptr<Session> session;
    try {
        session = context.sessions.ForkSession(request.source_session_id, request.name,
                                               request.instruction, model, agent_preset,
                                               request.run_mode);
    } catch (const std::exception& e) {
        // Store refusals (a pruned source, one being deleted) and
        // preset/model resolution failures alike; the registry already rolled
        // a minted row back on the latter.
        context.logger.warn("ForkSession failed: {}", e.what());
        throw LaunchError(ResolutionFailure(e, agent_preset.has_value(), model.has_value()),
                          e.what());
    } catch (...) {
        context.logger.warn("ForkSession failed: a non-standard exception");
        throw LaunchError(Code::kInternal, "forking the session threw a non-standard exception");
    }
    // The persisted row carries message_count and fork provenance the
    // in-memory info does not.
    const auto row = ReadRow(context, session->info().session_id);
    if (!row) throw LaunchError(Code::kInternal, "forked session row vanished");
    return *row;
}

}  // namespace minimal::agent

// SessionService: session management -- retention changes, the on-demand
// retention sweep, run groups, and the shared pieces the classic handlers
// use for them (Describe, FillRetention, DeleteReserved).

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "minimal/agent/policy.hpp"
#include "minimal/agent/retention_sweeper.hpp"
#include "minimal/agent/session_groups.hpp"
#include "minimal/agent/session_launch.hpp"
#include "minimal/common/group_title.hpp"
#include "minimal/config/permission_codec.hpp"
#include "minimal/rpc/event_translator.hpp"
#include "minimal/rpc/policy.hpp"
#include "minimal/rpc/proto_convert.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/rpc/stream_attachment.hpp"
#include "minimal/tools/tool_output_spill.hpp"

namespace minimal::rpc {
namespace {

// The statuses a caller may finish a group with; "running" is the start
// and "done" the server's own verdict on an abandoned group.
bool IsFinishStatus(const std::string& status) {
    return status == "ok" || status == "partial" || status == "failed";
}

grpc::Status Internal(const std::exception& e) {
    return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
}

// A group request's plugin_options, checked as a run's are (a plugin with no
// round gate, a value not a JSON object): set on a group, they reach every
// member's run, and a member must not be the first to be refused for them.
grpc::Status ParseGroupOptions(const agent::LaunchContext& launch,
                               const google::protobuf::Map<std::string, std::string>& raw,
                               bool allow_null, nlohmann::json& out) {
    const std::map<std::string, std::string> options(raw.begin(), raw.end());
    try {
        out = agent::ParsePluginOptions(launch.round_gates, options, allow_null);
    } catch (const agent::LaunchError& error) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, error.what());
    }
    return grpc::Status::OK;
}

}  // namespace

SessionServiceImpl::LiveView SessionServiceImpl::ViewOf(agent::Session& session) const {
    // The flag that ends a session's life, read before and again after the
    // state below: those reads are separate, and a session that began
    // terminating meanwhile must read where it ended up. A terminating
    // session leaves the registry first and then raises terminated(): either
    // one is NOT_LIVE, as the proto promises -- a reader that found the
    // session before it left still reports it gone.
    const auto ended = [&]() -> std::optional<v1::SessionLiveState> {
        if (session.terminated() || sessions_.Find(session.info().session_id).get() != &session) {
            return v1::SESSION_LIVE_STATE_NOT_LIVE;
        }
        return std::nullopt;
    };
    LiveView view;
    if (const auto state = ended()) {
        view.state = *state;
        return view;
    }
    // A prompt before busy: a worker parked on one is mid-turn (not idle),
    // and what matters to a reader is that it waits on someone. The open
    // prompts are the ones a reattaching stream would be replayed -- the
    // slot exists before the prompt is published (PendingRequests), so a
    // session reads WAITING no later than any client could see the question.
    // Not an EventTranslator (a test's own transport): no prompts to read.
    bool waiting = false;
    if (auto* transport = dynamic_cast<EventTranslator*>(session.transport().get())) {
        const auto open = transport->pending().OpenPrompts();
        if (!open.empty()) {
            waiting = true;
            view.state = v1::SESSION_LIVE_STATE_WAITING;
            const auto& prompt = open.front();
            switch (prompt.payload_case()) {
                case v1::ServerEvent::kPermissionRequest:
                    view.pending_prompt_kind = "permission";
                    view.pending_prompt_request_id = prompt.permission_request().request_id();
                    break;
                case v1::ServerEvent::kConfirmationRequest:
                    view.pending_prompt_kind = "confirmation";
                    view.pending_prompt_request_id = prompt.confirmation_request().request_id();
                    break;
                case v1::ServerEvent::kPluginPrompt:
                    view.pending_prompt_kind = prompt.plugin_prompt().kind();
                    view.pending_prompt_request_id = prompt.plugin_prompt().request_id();
                    break;
                default:
                    break;
            }
        }
    }
    if (!waiting) {
        view.state = session.idle() ? v1::SESSION_LIVE_STATE_IDLE : v1::SESSION_LIVE_STATE_RUNNING;
    }
    if (const auto state = ended()) return LiveView{*state, {}, {}};
    // A child session no longer owned -- its task ended -- reads ENDED while
    // it is idle. A person's turn or command in its tab runs as in any
    // session, and reads RUNNING or WAITING meanwhile. Read after idle(): the
    // ownership ends before the task's turn leaves the worker, so an idle
    // read of a child whose task ended always finds it ended.
    if (view.state == v1::SESSION_LIVE_STATE_IDLE && session.info().depth > 0 &&
        !session.owned()) {
        view.state = v1::SESSION_LIVE_STATE_ENDED;
    }
    return view;
}

SessionServiceImpl::LiveSnapshot SessionServiceImpl::SnapshotLive() const {
    LiveSnapshot snapshot;
    // Bounded by what the process has open, not by the store: one view per
    // live session. A session leaving between the two reads is simply absent.
    for (const auto& id : sessions_.LiveSessionIds()) {
        if (const auto session = sessions_.Find(id)) snapshot.emplace(id, ViewOf(*session));
    }
    return snapshot;
}

v1::SessionSummary SessionServiceImpl::Describe(const session::SessionSummary& row,
                                                const LiveSnapshot* live) const {
    v1::SessionSummary out = ToProto(row);
    LiveView view;
    if (live != nullptr) {
        if (const auto it = live->find(row.session_id); it != live->end()) view = it->second;
    } else if (const auto session = sessions_.Find(row.session_id)) {
        view = ViewOf(*session);
    }
    out.set_is_live(view.state != v1::SESSION_LIVE_STATE_NOT_LIVE);
    out.set_live_state(view.state);
    out.set_pending_prompt_kind(view.pending_prompt_kind);
    const auto& retention = settings_.sessions.retention;
    if (row.retention_class && !row.pruned_at_unix_ms) {
        out.set_retention_unknown(!retention.Defines(*row.retention_class));
        if (const auto at = agent::RetentionSweeper::ExpiresAt(retention, row.retention_class,
                                                               row.updated_at_unix_ms)) {
            out.set_expires_at_unix_ms(*at);
        }
    }
    return out;
}

v1::GroupSummary SessionServiceImpl::Describe(const session::GroupRecord& group) const {
    v1::GroupSummary out = ToProto(group);
    // ListGroups' count query: reading every member's row to test each
    // against the registry cost a full row per member.
    const auto live = db_.CountGroupMembersAmong({group.group_id}, sessions_.LiveSessionIds());
    const auto found = live.find(group.group_id);
    out.set_live_count(found == live.end() ? 0 : found->second);
    return out;
}

void SessionServiceImpl::FillRetention(const std::string& session_id,
                                       v1::SessionMetadataEvent& metadata) const {
    try {
        const auto root = db_.GetSession(session_id);
        if (!root || !root->retention_class) return;
        const auto& retention = settings_.sessions.retention;
        metadata.set_retention_class(*root->retention_class);
        metadata.set_retention_source(root->retention_source);
        metadata.set_retention_unknown(!retention.Defines(*root->retention_class));
        metadata.set_retention_seconds(retention.Seconds(*root->retention_class).value_or(-1));
    } catch (const std::exception& e) {
        logger_.warn("session {}: reading its retention for the status bar failed: {}",
                     session_id, e.what());
    }
}

grpc::Status SessionServiceImpl::DeleteReserved(const std::vector<std::string>& ids) {
    if (ids.empty()) return grpc::Status::OK;
    // Reserve first, then check: the reservation is refused for any id that
    // is attached, busy or claimed, and from here on no resume, fork or
    // sweep can reach one -- the gap the old "is the root live?" check left
    // open. A session nobody reads and nothing runs in is closed under the
    // claim, as a resume closes it: only one a client has open, or one still
    // working, holds the delete back.
    bool reserved = false;
    try {
        reserved = sessions_.TryReserveForDelete(ids);
    } catch (const std::exception& e) {
        return Internal(e);
    }
    if (!reserved) {
        std::string live;
        for (const auto& id : ids) {
            if (sessions_.Find(id) != nullptr) {
                live = id;
                break;
            }
        }
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            live.empty()
                                ? "a session in the set is being resumed, pruned or deleted; "
                                  "try again in a moment"
                                : "session '" + live +
                                      "' is open in a client or still working; a delete "
                                      "never takes an open session -- close it, or let its "
                                      "work finish, and delete again");
    }
    std::vector<session::PurgeTarget> spills;
    try {
        for (const auto& id : ids) {
            if (const auto row = db_.GetSession(id)) spills.push_back({id, row->project_root});
        }
        db_.DeleteSessions(ids);
    } catch (const std::exception& e) {
        sessions_.ReleaseRemoval(ids);
        return Internal(e);
    }
    // What plugins keep for these sessions goes with them: the rows this
    // delete found, so an id already gone is not announced twice. Told
    // under the claim, as the sweeper tells: released first, a session the
    // same id reaches meanwhile could have its fresh plugin state dropped.
    try {
        std::vector<std::string> deleted;
        deleted.reserve(spills.size());
        for (const auto& target : spills) deleted.push_back(target.session_id);
        sessions_.NotifySessionsDeleted(std::move(deleted));
    } catch (const std::exception& e) {
        logger_.warn("delete: telling plugins failed: {}", e.what());
    }
    sessions_.ReleaseRemoval(ids);
    for (const auto& target : spills) {
        if (target.project_root.empty()) continue;
        // Already under the project root; best-effort, like the sweeper's:
        // the rows are gone either way, a leftover directory is logged.
        const auto dir = tools::ToolOutputDir(target.project_root, target.session_id);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        if (ec) logger_.warn("delete: could not remove {}: {}", dir.string(), ec.message());
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ResolveGroup(const v1::GroupRef& ref,
                                              session::GroupRecord& out) const {
    if (ref.ref().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "a group reference is required");
    }
    std::string error;
    std::optional<session::GroupRecord> group;
    try {
        group = agent::ResolveGroupRef(db_, ref.ref(), ref.project_root(), error);
    } catch (const std::exception& e) {
        return Internal(e);
    }
    if (!group) return grpc::Status(grpc::StatusCode::NOT_FOUND, error);
    out = std::move(*group);
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::UpdateSession(grpc::ServerContext*,
                                               const v1::UpdateSessionRequest* request,
                                               v1::SessionSummary* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    if (request->session_id().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "session_id is required");
    }
    try {
        const auto root = db_.GetSession(request->session_id());
        if (!root) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND,
                                "no such session: " + request->session_id());
        }
        if (request->has_retention_class()) {
            const auto& retention = settings_.sessions.retention;
            if (!retention.Defines(request->retention_class())) {
                return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                    "unknown retention class '" + request->retention_class() +
                                        "'; defined are " + retention.Describe());
            }
            if (root->pruned_at_unix_ms) {
                return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                    "session " + root->session_id +
                                        " is a run record already; its transcript is gone");
            }
            // Refused in SQL too: a purge landing since the read above must
            // not be answered with a class change on a run record.
            if (!db_.SetRetention(root->session_id, request->retention_class(), "user")) {
                return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                    "session " + root->session_id +
                                        " is a run record already, or was deleted");
            }
            // Every attached tab of the session shows the class -- the same
            // announcement /retention makes.
            sessions_.AnnounceRetention(root->session_id);
        }
        const auto fresh = db_.GetSession(root->session_id);
        if (!fresh) return grpc::Status(grpc::StatusCode::NOT_FOUND, "the session was deleted");
        *response = Describe(*fresh);
    } catch (const std::exception& e) {
        return Internal(e);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::PruneSessions(grpc::ServerContext*,
                                               const v1::PruneSessionsRequest* request,
                                               v1::PruneSessionsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    agent::RetentionSweeper* sweeper = sessions_.retention_sweeper();
    if (sweeper == nullptr) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "retention is not running on this server");
    }
    agent::PruneRequest prune;
    prune.dry_run = request->dry_run();
    if (request->older_than_seconds() < 0) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "older_than_seconds must not be negative");
    }
    if (request->older_than_seconds() > 0) prune.older_than_seconds = request->older_than_seconds();
    for (const auto& name : request->classes()) {
        if (!settings_.sessions.retention.Defines(name)) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "unknown retention class '" + name + "'; defined are " +
                                    settings_.sessions.retention.Describe());
        }
        prune.classes.push_back(name);
    }
    prune.agent_presets.assign(request->agent_presets().begin(), request->agent_presets().end());
    if (!request->include_all_dirs()) {
        if (request->project_root().empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "project_root is required unless include_all_dirs is set");
        }
        prune.project_root = agent::CanonicalProjectPath(request->project_root());
        // A relative path canonicalizes to "", which would match no session:
        // refused, as CreateGroup refuses it, rather than an empty answer.
        if (prune.project_root->empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "project_root must be absolute");
        }
    }
    prune.records = request->records();
    // One page per call, the automatic batch at most: a page holds the store
    // the way one sweep batch does, and the client asks for the next.
    if (request->limit() < 0) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "limit must not be negative");
    }
    prune.page_size = request->limit() == 0
                          ? agent::kPurgeSessionsPerPass
                          : std::min(static_cast<std::size_t>(request->limit()),
                                     agent::kPurgeSessionsPerPass);
    prune.after = request->page_token();
    try {
        const auto report = sweeper->Run(prune);
        for (const auto& id : report.purged) response->add_purged_session_ids(id);
        for (const auto& id : report.deleted) response->add_deleted_session_ids(id);
        for (const auto& id : report.skipped_live) response->add_skipped_live_session_ids(id);
        for (const auto& id : report.closed_groups) response->add_closed_group_ids(id);
        response->set_next_page_token(report.next);
    } catch (const std::invalid_argument& e) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, e.what());
    } catch (const std::exception& e) {
        return Internal(e);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ListRetentionClasses(grpc::ServerContext*,
                                                      const v1::ListRetentionClassesRequest*,
                                                      v1::ListRetentionClassesResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    auto* keep = response->add_classes();
    keep->set_name(std::string(config::kRetentionKeep));
    keep->set_seconds(-1);
    for (const auto& [name, seconds] : settings_.sessions.retention.classes) {
        auto* entry = response->add_classes();
        entry->set_name(name);
        entry->set_seconds(seconds);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::CreateGroup(grpc::ServerContext*,
                                             const v1::CreateGroupRequest* request,
                                             v1::CreateGroupResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    const std::string project = agent::CanonicalProjectPath(request->project_root());
    if (project.empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "project_root is required and must be absolute");
    }
    if (!request->name().empty() && !agent::IsValidGroupName(request->name())) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "'" + request->name() +
                                "' is not a group name: use lowercase letters, digits, '.', '_' "
                                "and '-', starting with a letter or digit, at most " +
                                std::to_string(session::kGroupNameMaxChars) + " characters");
    }
    session::NewGroup base;
    base.tool = request->tool();
    base.idempotency_key = request->idempotency_key();
    if (request->has_title()) {
        std::string error;
        base.title = common::NormalizeGroupTitle(request->title(), error);
        if (!base.title) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, error);
    }
    if (!request->retention_class().empty()) {
        if (!settings_.sessions.retention.Defines(request->retention_class())) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "unknown retention class '" + request->retention_class() +
                                    "'; defined are " + settings_.sessions.retention.Describe());
        }
        base.retention_class = request->retention_class();
    }
    if (auto status = ParseGroupOptions(*launch_context_, request->plugin_options(),
                                        /*allow_null=*/false, base.plugin_options);
        !status.ok()) {
        return status;
    }
    try {
        if (!request->launched_by_session_id().empty()) {
            if (!db_.SessionExists(request->launched_by_session_id())) {
                return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                    "no session " + request->launched_by_session_id() +
                                        " to link to");
            }
            base.launched_by_session_id = request->launched_by_session_id();
        }
        std::string error;
        bool created = false;
        const std::string fallback = request->tool().empty() ? "group" : request->tool();
        // A keyed retry gets its first group back unchanged (the store looks
        // the key up before it considers the name).
        std::optional<session::GroupRecord> group;
        try {
            group = agent::CreateGroupFromSpec(db_, "new:" + request->name() + "@" + project,
                                               project, fallback, base, error, &created);
        } catch (const std::runtime_error& e) {
            // The launcher deleted between the check above and the insert.
            if (std::string_view(e.what()).find("launching session not found") !=
                std::string_view::npos) {
                return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, e.what());
            }
            throw;
        }
        if (!group) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, error);
        *response->mutable_group() = Describe(*group);
        response->set_created(created);
    } catch (const std::exception& e) {
        return Internal(e);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::GetGroup(grpc::ServerContext*, const v1::GroupRef* request,
                                          v1::GroupSummary* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    session::GroupRecord group;
    if (auto status = ResolveGroup(*request, group); !status.ok()) return status;
    try {
        *response = Describe(group);
    } catch (const std::exception& e) {
        return Internal(e);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ListGroups(grpc::ServerContext*,
                                            const v1::ListGroupsRequest* request,
                                            v1::ListGroupsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    std::optional<std::string> project;
    if (!request->include_all_dirs()) {
        if (request->project_root().empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "project_root is required unless include_all_dirs is set");
        }
        // The form groups are stored in (CreateGroup's), so a trailing slash
        // or a "." component still finds them.
        project = agent::CanonicalProjectPath(request->project_root());
        if (project->empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "project_root must be absolute");
        }
    }
    session::GroupsPage page;
    if (request->has_before_last_activity() && request->has_before_id()) {
        page.before_last_activity = request->before_last_activity();
        page.before_id = request->before_id();
    } else if (request->has_before_last_activity() || request->has_before_id()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "before_last_activity and before_id must be set together");
    }
    // One probe row past the page: whether more match is the store's answer.
    const int page_size = ListPageSize(request->limit());
    page.limit = page_size + 1;
    try {
        auto groups = db_.ListGroups(project, request->include_deleted(), page);
        if (groups.size() > static_cast<std::size_t>(page_size)) {
            groups.resize(static_cast<std::size_t>(page_size));
            auto* cursor = response->mutable_next_cursor();
            cursor->set_last_activity_unix_ms(groups.back().last_activity_unix_ms);
            cursor->set_group_id(groups.back().group_id);
        }
        // Live members for the whole page in one query (Describe asks one
        // per group): the live set is the registry's, and small.
        std::vector<std::string> ids;
        ids.reserve(groups.size());
        for (const auto& group : groups) ids.push_back(group.group_id);
        const auto live = db_.CountGroupMembersAmong(ids, sessions_.LiveSessionIds());
        for (const auto& group : groups) {
            v1::GroupSummary& out = *response->add_groups();
            out = ToProto(group);
            const auto found = live.find(group.group_id);
            out.set_live_count(found == live.end() ? 0 : found->second);
        }
    } catch (const std::exception& e) {
        return Internal(e);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::UpdateGroup(grpc::ServerContext*,
                                             const v1::UpdateGroupRequest* request,
                                             v1::GroupSummary* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    session::GroupRecord group;
    if (auto status = ResolveGroup(request->group(), group); !status.ok()) return status;
    // Validate every change before applying any.
    if (request->has_name() && !agent::IsValidGroupName(request->name())) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "'" + request->name() +
                                "' is not a group name: use lowercase letters, digits, '.', '_' "
                                "and '-', starting with a letter or digit, at most " +
                                std::to_string(session::kGroupNameMaxChars) + " characters");
    }
    if (request->has_status() && !IsFinishStatus(request->status())) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "a group finishes as ok, partial or failed, not '" +
                                request->status() + "'");
    }
    if (request->has_retention_class() &&
        !settings_.sessions.retention.Defines(request->retention_class())) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "unknown retention class '" + request->retention_class() +
                                "'; defined are " + settings_.sessions.retention.Describe());
    }
    std::optional<std::string> title;
    if (request->has_title()) {
        std::string error;
        title = common::NormalizeGroupTitle(request->title(), error);
        if (!title) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, error);
    }
    nlohmann::json option_changes;
    if (auto status = ParseGroupOptions(*launch_context_, request->plugin_options(),
                                        /*allow_null=*/true, option_changes);
        !status.ok()) {
        return status;
    }
    if (group.deleted_at_unix_ms) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                            "group '" + group.name + "' was deleted");
    }
    try {
        if (request->add_session_ids_size() > 0) {
            std::vector<std::string> ids(request->add_session_ids().begin(),
                                         request->add_session_ids().end());
            std::vector<std::string> refusals;
            if (!db_.AddToGroup(group.group_id, ids, refusals)) {
                std::string message = "nothing was added:";
                for (const auto& line : refusals) message += "\n  " + line;
                return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, message);
            }
            // The group's watchers gain the live ones (their sessions keep
            // the group they started with until they are resumed).
            sessions_.status_hub().Regrouped(ids, group.group_id);
        }
        if (request->has_name()) db_.RenameGroup(group.group_id, request->name());
        if (title && !db_.UpdateGroupTitle(group.group_id, *title)) {
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                "group '" + group.name + "' was deleted");
        }
        if (request->has_status()) {
            db_.FinishGroup(group.group_id, request->status(), request->output_path());
        }
        if (request->has_retention_class()) {
            db_.SetGroupRetention(group.group_id, request->retention_class());
        }
        if (!option_changes.empty() &&
            !db_.UpdateGroupPluginOptions(group.group_id, option_changes)) {
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                "group '" + group.name + "' was deleted");
        }
        const auto fresh = db_.GetGroup(group.group_id);
        if (!fresh) return grpc::Status(grpc::StatusCode::NOT_FOUND, "the group vanished");
        *response = Describe(*fresh);
    } catch (const std::exception& e) {
        return Internal(e);
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::DeleteGroup(grpc::ServerContext*,
                                             const v1::GroupRef* request,
                                             v1::DeleteGroupResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    session::GroupRecord group;
    if (auto status = ResolveGroup(*request, group); !status.ok()) return status;
    // Tombstone FIRST: from here no session can join (CreateSession and
    // AddToGroup refuse a deleted group under the store's lock), so the
    // member set read next is final -- a member joining between a snapshot
    // and the tombstone used to survive as a member of a deleted group. A
    // refusal below (a live member) lifts the tombstone again; a store
    // failure part-way leaves the group marked deleted, and deleting it
    // again finishes the job.
    const bool already_deleted = group.deleted_at_unix_ms.has_value();
    std::vector<std::string> ids;
    try {
        if (!already_deleted && !db_.MarkGroupDeleted(group.group_id)) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND, "the group vanished");
        }
        session::ListSessionsFilter members;
        members.group_id = group.group_id;
        members.include_pruned = true;
        std::set<std::string> seen;
        for (const auto& member : db_.ListSessions(members)) {
            for (const auto& id : db_.SubtreeIds(member.session_id, /*include_launched=*/true)) {
                if (seen.insert(id).second) ids.push_back(id);
            }
        }
    } catch (const std::exception& e) {
        return Internal(e);
    }
    if (auto status = DeleteReserved(ids); !status.ok()) {
        if (!already_deleted && status.error_code() == grpc::StatusCode::FAILED_PRECONDITION) {
            try {
                db_.UnmarkGroupDeleted(group.group_id);
            } catch (const std::exception& e) {
                logger_.warn("DeleteGroup({}): restoring the refused group failed: {}",
                             group.group_id, e.what());
            }
        }
        return status;
    }
    for (const auto& id : ids) response->add_deleted_session_ids(id);
    return grpc::Status::OK;
}

}  // namespace minimal::rpc

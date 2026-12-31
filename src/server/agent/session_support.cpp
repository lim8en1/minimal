#include "minimal/agent/session_support.hpp"

#include <algorithm>
#include <utility>

#include "minimal/agent/session_launch.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::agent {

SessionSupport::SessionSupport(common::Logger& logger) : logger_(logger) {}

void SessionSupport::Wire(SessionRegistry& sessions, session::SessionDatabase& db,
                          const AgentPresetRegistry& presets, SessionSupportLaunch launch) {
    sessions_ = &sessions;
    db_ = &db;
    presets_ = &presets;
    launch_ = launch;
    // Built once here: HistoryFor's gone-from-the-registry fallback hands this
    // out, and it must outlive every caller's use of it -- which the service
    // (process lifetime, like its targets) guarantees.
    db_reader_ = std::make_shared<session::SessionReader>(db);
}

std::optional<SessionLlm> SessionSupport::LlmForSession(const std::string& session_id) {
    if (sessions_ == nullptr) return std::nullopt;
    const auto session = sessions_->Find(session_id);
    if (session != nullptr) {
        auto provider = session->ProviderSnapshot();
        if (provider == nullptr) return std::nullopt;
        // preset_snapshot() takes the session lock; the model name rides the preset
        // the same way it reaches BuildChatRequest, so a title goes to exactly the
        // model the session is conversing with.
        return SessionLlm{std::move(provider), session->preset_snapshot().provider.model_name};
    }

    // GONE FROM THE REGISTRY, NOT GONE FROM THE WORLD. A one-shot headless
    // turn closes its stream the instant TurnCompletedEvent lands, which can
    // terminate and erase the session BEFORE the observer thread delivers
    // OnTurnCompleted -- a queued notification must not race teardown and lose.
    // The DB row is the authoritative record of which preset and model the
    // session ran, and the resolver hands back the same shared instance the
    // session held.
    if (db_ == nullptr || presets_ == nullptr) return std::nullopt;
    // The store read is inside the try too: a plugin calling this degrades on
    // a store error the way it does on an unknown session.
    try {
        const auto row = db_->GetSession(session_id);
        if (!row) return std::nullopt;
        ProviderResolver& resolver = sessions_->resolver();
        const auto model = row->model ? common::SplitModelRef(*row->model) : std::nullopt;
        // The session's own project root: a project-local preset resolves
        // only against it, and a global one of the same name must not stand in.
        const AgentPreset preset = resolver.ResolveModel(
            presets_->Resolve(row->agent_preset, row->project_root, false, model), model);
        auto provider = resolver.Acquire(preset);
        logger_.info("session {}: titling through the preset '{}' (session already ended)",
                     session_id, row->agent_preset);
        return SessionLlm{std::move(provider), preset.provider.model_name};
    } catch (const std::exception& error) {
        logger_.warn("session {}: session-support could not re-resolve the stored session: {}",
                     session_id, error.what());
        return std::nullopt;
    }
}

std::optional<SessionLlm> SessionSupport::ResolveModelRef(const std::string& provider_model) {
    if (sessions_ == nullptr) return std::nullopt;
    std::string error;
    auto resolved = sessions_->resolver().ResolveLlm(provider_model, error);
    if (!resolved) {
        logger_.warn("session-support model override {}", error);
        return std::nullopt;
    }
    return SessionLlm{std::move(resolved->provider), resolved->model->provider.model_name};
}

std::string SessionSupport::ModelRefProblem(const std::string& provider_model) {
    if (sessions_ == nullptr) {
        if (early_resolver_ != nullptr) return early_resolver_->ModelRefProblem(provider_model);
        // Could not check, so said the way callers branch on (config_check.hpp).
        return "not checked: the server has no sessions to resolve it with";
    }
    // Resolve-only: a config check must not build and cache a provider.
    return sessions_->resolver().ModelRefProblem(provider_model);
}

std::shared_ptr<const session::SessionReader> SessionSupport::HistoryFor(
    const std::string& session_id) {
    if (sessions_ == nullptr) return nullptr;
    const auto session = sessions_->Find(session_id);
    if (session != nullptr) return session->history_reader();
    // Same body as LlmForSession's fallback: the session can be erased from the
    // registry before a queued OnTurnCompleted dispatches. SessionReader is a
    // thin read-only view over the database -- the exact class and the exact
    // data the session's own reader served -- so the transcript survives the
    // session object. A session that never existed stays null (the unknown-id
    // contract), which is what separates "gone" from "never was": db_ ==
    // nullptr means unwired, not degraded.
    if (db_ == nullptr) return nullptr;
    try {
        if (!db_->SessionExists(session_id)) return nullptr;
    } catch (const std::exception& error) {
        logger_.warn("session {}: session-support could not look the session up: {}",
                     session_id, error.what());
        return nullptr;
    }
    return db_reader_;
}

bool SessionSupport::RenameSession(const std::string& session_id, const std::string& name) {
    if (db_ == nullptr || sessions_ == nullptr) return false;
    if (name.empty()) {
        logger_.warn("session {}: refusing to rename to an empty name", session_id);
        return false;
    }
    // A name the user chose at creation is a decision, not a placeholder. The
    // free default-name rule protects it with its `name = ''` guard; the
    // generated-title path protects it here, by refusing -- atomically, in the
    // SQL itself (UpdateSessionNameUnlessExplicit), not via a separate
    // IsExplicitlyNamed check beforehand: a check-then-act pair here raced a
    // concurrent user /rename landing in between, letting this titler seam
    // clobber a rename that arrived after the check but before the write.
    try {
        if (!db_->UpdateSessionNameUnlessExplicit(session_id, name)) {
            logger_.info("session {}: not renamed (explicitly named, or unknown session)",
                         session_id);
            return false;
        }
    } catch (const std::exception& error) {
        logger_.warn("session {}: rename failed in the store: {}", session_id, error.what());
        return false;
    }
    // Best effort -- a terminated session has no live object to update and no
    // attached client to notify; the database row is the authoritative record.
    if (auto session = sessions_->Find(session_id)) {
        session->SetName(name);
    }
    return true;
}

SessionGroupLookup SessionSupport::GroupOfSession(const std::string& session_id) {
    if (db_ == nullptr) return {};
    // The store reads inside the try: the interface's no-throw contract.
    try {
        const auto row = db_->GetSession(session_id);
        if (!row || !row->group_id) return {};
        const auto group = db_->GetGroup(*row->group_id);
        if (!group || group->deleted_at_unix_ms) return {};
        SessionGroupInfo out;
        out.group_id = group->group_id;
        out.name = group->name;
        out.title = group->title;
        out.titled = !group->title_source.empty();
        out.first_member_session_id = db_->FirstGroupMember(group->group_id).value_or("");
        return {std::move(out), false};
    } catch (const std::exception& error) {
        logger_.warn("session {}: session-support could not read its group: {}", session_id,
                     error.what());
        return {std::nullopt, /*failed=*/true};
    }
}

std::optional<std::vector<std::string>> SessionSupport::GroupMembers(const std::string& group_id) {
    if (db_ == nullptr) return std::nullopt;
    try {
        const auto group = db_->GetGroup(group_id);
        if (!group || group->deleted_at_unix_ms) return std::nullopt;
        session::ListSessionsFilter filter;
        filter.group_id = group_id;
        filter.include_pruned = true;
        std::vector<session::SessionSummary> rows = db_->ListSessions(filter);
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.created_at_unix_ms != b.created_at_unix_ms
                       ? a.created_at_unix_ms < b.created_at_unix_ms
                       : a.session_id < b.session_id;
        });
        std::vector<std::string> members;
        members.reserve(rows.size());
        for (auto& row : rows) {
            if (!row.root_session_id) members.push_back(std::move(row.session_id));
        }
        return members;
    } catch (const std::exception& error) {
        logger_.warn("group {}: session-support could not list its members: {}", group_id,
                     error.what());
        return std::nullopt;
    }
}

bool SessionSupport::SetGroupTitle(const std::string& group_id, const std::string& title) {
    if (db_ == nullptr) return false;
    if (std::all_of(title.begin(), title.end(), common::IsAsciiSpace)) {
        logger_.warn("group {}: refusing an empty title", group_id);
        return false;
    }
    // The guard is in the SQL (SetGroupTitleIfUntitled), not a read before
    // the write: a user's `group title` landing between the two must win.
    // Nothing live to update: lists read the row.
    try {
        if (!db_->SetGroupTitleIfUntitled(group_id, title)) {
            logger_.info("group {}: not titled (already titled, unknown or deleted)", group_id);
            return false;
        }
    } catch (const std::exception& error) {
        logger_.warn("group {}: session-support could not set its title: {}", group_id,
                     error.what());
        return false;
    }
    return true;
}

SessionReopen SessionSupport::ReopenSession(const std::string& session_id) {
    if (sessions_ == nullptr || db_ == nullptr || launch_.settings == nullptr) {
        return {SessionReopenOutcome::kUnavailable, "sessions cannot be reopened here yet"};
    }
    if (const auto live = sessions_->Find(session_id); live != nullptr && !live->terminated()) {
        return {SessionReopenOutcome::kOpen, ""};
    }
    // Gone is read from the row, not from a launch error's code: a refusal
    // for a pruned transcript shares its code with a preset that no longer
    // resolves, and only the first means "never again".
    try {
        const auto row = db_->GetSession(session_id);
        if (!row) return {SessionReopenOutcome::kGone, "no such session"};
        if (row->pruned_at_unix_ms) {
            return {SessionReopenOutcome::kGone, "its transcript was pruned"};
        }
    } catch (const std::exception& error) {
        logger_.warn("session {}: session-support could not read it to reopen: {}", session_id,
                     error.what());
        return {SessionReopenOutcome::kFailed, error.what()};
    }
    const LaunchContext context{*sessions_,      *db_, *launch_.settings, logger_,
                                launch_.advisors, launch_.signal_router, launch_.round_gates};
    LaunchRequest request;
    request.session_id = session_id;
    try {
        (void)Launch(context, request);
    } catch (const LaunchError& error) {
        switch (error.code()) {
            case LaunchError::Code::kNotFound:
                return {SessionReopenOutcome::kGone, error.what()};
            case LaunchError::Code::kAlreadyExists:
                // Opened meanwhile (attached, or busy): what the caller
                // wanted. Or the id is held by a delete, a prune or another
                // resume under way, with nothing live yet: not now.
                if (const auto live = sessions_->Find(session_id);
                    live != nullptr && !live->terminated()) {
                    return {SessionReopenOutcome::kOpen, ""};
                }
                logger_.info("session {}: not reopened: its id is held by a delete, a prune "
                             "or another reopen under way",
                             session_id);
                return {SessionReopenOutcome::kFailed,
                        "its id is held by a delete, a prune or another reopen under way"};
            case LaunchError::Code::kInvalidArgument:
            case LaunchError::Code::kFailedPrecondition:
            case LaunchError::Code::kInternal:
                break;
        }
        logger_.warn("session {}: session-support could not reopen it: {}", session_id,
                     error.what());
        return {SessionReopenOutcome::kFailed, error.what()};
    } catch (const std::exception& error) {
        logger_.warn("session {}: session-support could not reopen it: {}", session_id,
                     error.what());
        return {SessionReopenOutcome::kFailed, error.what()};
    }
    return {SessionReopenOutcome::kOpen, ""};
}

std::vector<SessionListing> SessionSupport::ListSessions(const SessionListQuery& query) {
    if (db_ == nullptr || sessions_ == nullptr) return {};
    try {
        return ListSessionsUnguarded(query);
    } catch (const std::exception& error) {
        logger_.warn("session-support could not list sessions: {}", error.what());
        return {};
    }
}

std::vector<SessionListing> SessionSupport::ListSessionsUnguarded(const SessionListQuery& query) {
    std::vector<SessionListing> out;
    const auto to_listing = [this](const session::SessionSummary& row) {
        return SessionListing{row.session_id,          row.launched_by_session_id.value_or(""),
                              row.name,                row.project_root,
                              row.agent_preset,        row.updated_at_unix_ms,
                              sessions_->Find(row.session_id) != nullptr};
    };
    if (query.live_only) {
        // The open set, row by row: a live listing must not scan every stored
        // session to find the few that are open.
        for (const auto& id : sessions_->LiveSessionIds()) {
            const auto row = db_->GetSession(id);
            if (!row) continue;
            if (query.project_root && row->project_root != *query.project_root) continue;
            out.push_back(to_listing(*row));
        }
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
            return a.updated_at_unix_ms > b.updated_at_unix_ms;
        });
        return out;
    }
    session::ListSessionsFilter filter;
    filter.project_root = query.project_root;
    filter.limit = query.limit;
    filter.roots_only = query.roots_only;
    for (const auto& row : db_->ListSessions(filter)) out.push_back(to_listing(row));
    return out;
}

}  // namespace minimal::agent

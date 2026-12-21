#include "project_scope.hpp"

#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <system_error>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::cost_tracker {
namespace {

// lexically_normal keeps a trailing separator as an empty last component
// ("/a/b/" -> "/a/b/"), which would never match "/a/b/c"'s "c".
std::filesystem::path Normal(std::string_view text) {
    std::filesystem::path path = std::filesystem::path(text).lexically_normal();
    if (!path.has_filename() && path.has_parent_path() && path != path.root_path()) {
        path = path.parent_path();
    }
    return path;
}

}  // namespace

bool PathWithin(std::string_view root, std::string_view path) {
    if (root.empty() || path.empty()) return false;
    const std::filesystem::path base = Normal(root);
    const std::filesystem::path full = Normal(path);
    auto it = full.begin();
    for (const auto& component : base) {
        if (it == full.end() || *it != component) return false;
        ++it;
    }
    return true;
}

StoredProjects SessionDatabaseProjects(const plugins::ServiceRegistry* services) {
    if (services == nullptr) return {};
    struct Memo {
        std::mutex mtx;
        std::shared_ptr<const ProjectMap> projects;
    };
    // Shared by every copy of the function: the RPC and the command list once
    // between them. Reports run on gRPC handler and command threads at once.
    auto memo = std::make_shared<Memo>();
    return [services, memo]() -> std::shared_ptr<const ProjectMap> {
        std::lock_guard<std::mutex> lock(memo->mtx);
        if (memo->projects) return memo->projects;
        auto* support = static_cast<agent::SessionSupportService*>(
            services->Find(agent::kSessionSupportServiceName));
        if (support == nullptr) return nullptr;
        agent::SessionListQuery query;
        query.live_only = false;  // every stored session, subagents included
        auto projects = std::make_shared<ProjectMap>();
        // A database that cannot answer leaves old histories unplaced for this
        // report, not the report failed: they would otherwise count as
        // unreadable. Not kept, so the next report asks again.
        try {
            for (auto& listing : support->ListSessions(query)) {
                projects->emplace(std::move(listing.session_id), std::move(listing.project_root));
            }
        } catch (const std::exception& error) {
            minimal::common::DefaultLogger().warn(
                "cost-tracker: cannot list stored sessions to place older cost histories in a "
                "project: {}",
                error.what());
            return nullptr;
        }
        // An empty listing is not kept, and answers nothing: a history that
        // lacks its root was written by a session the database had a row
        // for, so "no sessions at all" says the service could not list
        // (not wired yet, or a host without the capability) -- memoised, it
        // undercounted every scoped report for the life of the process.
        if (projects->empty()) return nullptr;
        memo->projects = std::move(projects);
        return memo->projects;
    };
}

std::string ResolveProjectRoot(std::string_view root) {
    std::error_code error;
    const auto resolved = std::filesystem::weakly_canonical(std::filesystem::path(root), error);
    return error || resolved.empty() ? std::string(root) : resolved.string();
}

ProjectScope::ProjectScope(std::string_view root, StoredProjects stored)
    : root_(ResolveProjectRoot(root)), stored_(std::move(stored)) {}

bool ProjectScope::Holds(const std::string& session_root) {
    // A relative root would resolve against the SERVER's cwd, which is no
    // session's directory.
    if (session_root.empty() || !std::filesystem::path(session_root).is_absolute()) return false;
    const auto [it, inserted] = held_.try_emplace(session_root, false);
    if (inserted) it->second = PathWithin(root_, ResolveProjectRoot(session_root));
    return it->second;
}

bool ProjectScope::Contains(const std::string& session_id, const SessionHistory& history) {
    if (!history.project_root.empty()) return Holds(history.project_root);
    if (!asked_) {
        asked_ = true;
        if (stored_) fallback_ = stored_();
    }
    if (fallback_ == nullptr) {
        if (stored_) ++unplaced_;
        return false;
    }
    const auto it = fallback_->find(session_id);
    return it != fallback_->end() && Holds(it->second);
}

std::string ProjectRootError(std::string_view root) {
    if (root.empty()) return "the project directory is empty";
    if (!std::filesystem::path(root).is_absolute()) {
        return "the project directory '" + std::string(root) + "' is not an absolute path";
    }
    return "";
}

}  // namespace minimal::cost_tracker

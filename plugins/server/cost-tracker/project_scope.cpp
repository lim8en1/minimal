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
    // What the process learned about old histories: their session's root, or
    // "" for one the database has no row (or no root) for. Shared by every
    // copy of the function -- the RPC's and the command's -- and only ever
    // holds ids a report asked about, which are the blobs that predate
    // project_root: a set that never grows.
    struct Memo {
        std::mutex mtx;
        ProjectMap placed;
    };
    auto memo = std::make_shared<Memo>();
    return [services, memo]() -> ProjectLookup {
        // This report's listing, fetched on its first id the memo lacks, and
        // dropped with the report: each report lists at most once -- a
        // listing that failed is not retried for its next id -- and the
        // memo, filled under its lock, spares the rest. The lock is held
        // across the listing on purpose: concurrent reports then wait for
        // one listing and read its answers, instead of each scanning.
        struct Listing {
            std::shared_ptr<const ProjectMap> projects;
            bool failed = false;
        };
        auto listing = std::make_shared<Listing>();
        return [services, memo, listing](const std::string& session_id)
                   -> std::optional<std::string> {
            std::lock_guard<std::mutex> lock(memo->mtx);
            if (const auto it = memo->placed.find(session_id); it != memo->placed.end()) {
                return it->second;
            }
            if (listing->failed) return std::nullopt;
            if (listing->projects == nullptr) {
                auto* support = static_cast<agent::SessionSupportService*>(
                    services->Find(agent::kSessionSupportServiceName));
                // No service at all: nothing could ever place it, so it is
                // in no project rather than unplaced -- an incomplete report
                // would be rebuilt every kIncompleteReportRetry for good.
                if (support == nullptr) return std::string();
                agent::SessionListQuery query;
                query.live_only = false;  // every stored session, subagents included
                auto projects = std::make_shared<ProjectMap>();
                // A database that cannot answer leaves old histories unplaced
                // for this report, not the report failed: they would otherwise
                // count as unreadable. Nothing is kept, so the next report
                // asks again.
                try {
                    for (auto& row : support->ListSessions(query)) {
                        projects->emplace(std::move(row.session_id), std::move(row.project_root));
                    }
                } catch (const std::exception& error) {
                    minimal::common::DefaultLogger().warn(
                        "cost-tracker: cannot list stored sessions to place older cost histories "
                        "in a project: {}",
                        error.what());
                    listing->failed = true;
                    return std::nullopt;
                }
                // An empty listing answers nothing: a history that lacks its
                // root was written by a session the database had a row for,
                // so "no sessions at all" says the service could not list
                // (not wired yet) -- kept, it would undercount every scoped
                // report for the life of the process.
                if (projects->empty()) {
                    listing->failed = true;
                    return std::nullopt;
                }
                listing->projects = std::move(projects);
            }
            const auto row = listing->projects->find(session_id);
            std::string root = row != listing->projects->end() ? row->second : std::string();
            memo->placed.emplace(session_id, root);
            return root;
        };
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
        if (stored_) lookup_ = stored_();
    }
    if (!lookup_) {
        if (stored_) ++unplaced_;
        return false;
    }
    const auto root = lookup_(session_id);
    if (!root) {
        ++unplaced_;
        return false;
    }
    return Holds(*root);
}

std::string ProjectRootError(std::string_view root) {
    if (root.empty()) return "the project directory is empty";
    if (!std::filesystem::path(root).is_absolute()) {
        return "the project directory '" + std::string(root) + "' is not an absolute path";
    }
    return "";
}

}  // namespace minimal::cost_tracker

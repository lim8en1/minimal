#pragma once

// Per-project cost: which stored sessions belong to a directory. A session
// belongs when its project root IS the directory or lies anywhere under it,
// so a monorepo's root sums every sub-project started inside it.
//
// WHERE A SESSION'S PROJECT COMES FROM. The blob's own project_root (pinned
// by the first recorded turn, cost_store.hpp), else the session database's
// row for it -- blobs written before the field existed have none, and the
// database has every session's root (a subagent's is its parent's). A
// session neither knows (its database row deleted, its blob old) belongs to
// no project: it still counts in "all", never in a project's total.
//
// LEXICAL, NOT CANONICAL. Roots are compared as the clients sent them,
// normalised ("a/./b/" is "a/b") but never resolved: a session started
// through a symlinked path belongs to the link's spelling. Resolving would
// stat directories that may be long gone, on every report.

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "cost_store.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::cost_tracker {

// True when `path` is `root` or lies under it, component by component
// ("/a/foo" is not under "/a/fo"). An empty root or path holds nothing.
bool PathWithin(std::string_view root, std::string_view path);

// Session id -> project root for every session the session database holds.
// An empty function means no database to ask (a test, or a host without
// the session-support seam): old blobs then belong to no project.
using StoredProjects = std::function<std::unordered_map<std::string, std::string>()>;

// The production StoredProjects: core's session-support service, found
// through `services` when called (it is provided after plugins register).
// Null `services` gives the empty function.
StoredProjects SessionDatabaseProjects(const plugins::ServiceRegistry* services);

// One report's filter. Asks `stored` at most once, and only when a blob
// lacking project_root is met.
class ProjectScope {
public:
    ProjectScope(std::string root, StoredProjects stored)
        : root_(std::move(root)), stored_(std::move(stored)) {}

    const std::string& root() const { return root_; }

    bool Contains(const std::string& session_id, const SessionHistory& history);

private:
    std::string root_;
    StoredProjects stored_;
    std::optional<std::unordered_map<std::string, std::string>> fallback_;
};

// "" when `root` can scope a report, else why not -- the RPC's and the
// command's shared check. Relative paths are refused: a server has no
// meaningful cwd to resolve them against.
std::string ProjectRootError(std::string_view root);

}  // namespace minimal::cost_tracker

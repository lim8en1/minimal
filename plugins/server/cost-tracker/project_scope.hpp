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
// PHYSICAL PATHS. Both sides are compared with their symlinks resolved, as
// far as the directory still exists (ResolveProjectRoot): a client's
// getcwd() already names /tmp/x as /private/tmp/x on macOS, while a shell's
// `"project": "$PWD"` or another client's root may keep the link. Each
// distinct root is resolved once per report; a root whose directory is gone
// compares as stored.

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
    // `root` is resolved by ResolveProjectRoot.
    ProjectScope(std::string_view root, StoredProjects stored);

    // The resolved directory the scope holds -- what a report echoes.
    const std::string& root() const { return root_; }

    bool Contains(const std::string& session_id, const SessionHistory& history);

private:
    bool Holds(const std::string& session_root);

    std::string root_;
    std::unordered_map<std::string, bool> held_;  // per distinct session root
    StoredProjects stored_;
    std::optional<std::unordered_map<std::string, std::string>> fallback_;
};

// `root` with its symlinks resolved, as far as it exists (weakly_canonical);
// unchanged when resolving fails.
std::string ResolveProjectRoot(std::string_view root);

// "" when `root` can scope a report, else why not -- the RPC's and the
// command's shared check. Relative paths are refused: a server has no
// meaningful cwd to resolve them against.
std::string ProjectRootError(std::string_view root);

}  // namespace minimal::cost_tracker

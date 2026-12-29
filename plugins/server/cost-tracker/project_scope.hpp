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
// no project: it still counts in "all", never in a project's total. Nor does
// a session whose root is relative -- it names no directory without the
// client's cwd.
//
// THE DATABASE IS LISTED AT MOST ONCE PER REPORT, and only what was asked is
// kept. The listing is unbounded (every stored session), but it is only
// needed for blobs that predate project_root, and that set never grows:
// every new turn records its root. So a report that meets such a blob lists
// the database once, and the process keeps the answer for the old blobs it
// asked about -- their roots, or that the database has none -- never the
// listing itself: a long-running server would otherwise hold every session it
// ever stored. Every report walks every blob, so after one complete report
// no later one lists again. A listing that fails, or comes back empty, places
// nothing: this report counts the histories it could not place (unplaced()),
// and the next one asks again.
//
// PHYSICAL PATHS. Both sides are compared with their symlinks resolved, as
// far as the directory still exists (ResolveProjectRoot): a client's
// getcwd() already names /tmp/x as /private/tmp/x on macOS, while a shell's
// `"project": "$PWD"` or another client's root may keep the link. Each
// distinct root is resolved once per report; a root whose directory is gone
// compares as stored.

#include <functional>
#include <memory>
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
// LEXICAL: "." and ".." are normalised away, symlinks are not resolved --
// ProjectScope resolves both sides before asking.
bool PathWithin(std::string_view root, std::string_view path);

// One report's view of the session database: the project root of an old
// history's session ("" when the database knows none), or nullopt when the
// database could not answer -- the history is then unplaced.
using ProjectMap = std::unordered_map<std::string, std::string>;
using ProjectLookup = std::function<std::optional<std::string>(const std::string& session_id)>;
// Opens one report's lookup. Null when there is nothing to ask (a test): old
// blobs then belong to no project.
using StoredProjects = std::function<ProjectLookup()>;

// The production StoredProjects: core's session-support service, found
// through `services` when called (it is provided after plugins register).
// Each report's lookup lists the database at most once, on its first old
// history the process has not placed before; the process keeps what was
// asked (above). A host without the service places old blobs in no project,
// as a null StoredProjects does -- there is nothing a later report could
// learn. Null `services` gives the empty function.
StoredProjects SessionDatabaseProjects(const plugins::ServiceRegistry* services);

// One report's filter. Opens `stored`'s lookup at most once, and only when a
// blob lacking project_root is met.
class ProjectScope {
public:
    // `root` is resolved by ResolveProjectRoot.
    ProjectScope(std::string_view root, StoredProjects stored);

    // The resolved directory the scope holds -- what a report echoes.
    const std::string& root() const { return root_; }

    bool Contains(const std::string& session_id, const SessionHistory& history);

    // Older histories (no project_root of their own) the session database
    // could not place because the listing failed: the report undercounts by
    // them, says so, and a cache must not keep it for long.
    int unplaced() const { return unplaced_; }
    bool complete() const { return unplaced_ == 0; }

private:
    bool Holds(const std::string& session_root);

    std::string root_;
    std::unordered_map<std::string, bool> held_;  // per distinct session root
    StoredProjects stored_;
    bool asked_ = false;
    int unplaced_ = 0;
    ProjectLookup lookup_;  // null: none to ask
};

// `root` with its symlinks resolved, as far as it exists (weakly_canonical);
// unchanged when resolving fails.
std::string ResolveProjectRoot(std::string_view root);

// "" when `root` can scope a report, else why not -- the RPC's and the
// command's shared check. Relative paths are refused: a server has no
// meaningful cwd to resolve them against.
std::string ProjectRootError(std::string_view root);

}  // namespace minimal::cost_tracker

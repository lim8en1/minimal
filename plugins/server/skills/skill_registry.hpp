#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace minimal::config {
class ProjectTrustQuery;
}  // namespace minimal::config

namespace minimal::skills {

// One candidate under skills/. EVERY entry directly under the directory gets a
// record -- including ones that failed to load. `loaded` plus `load_error` are
// the diagnostics; consumers (the system-prompt listing, SkillTool) filter on
// `loaded` rather than assuming All() is all healthy.
struct SkillMeta {
    std::string name;  // directory name under skills/ -- the canonical identity
    std::string description;  // frontmatter; empty when not loaded
    std::filesystem::path body_path;  // the SKILL.md candidate path
    // Frontmatter `learned: true`: the model wrote this skill (the memory
    // plugin's memory_save). Access policy can address learned skills as a
    // class (`@learned`, skill_access.hpp); deleting the line promotes the
    // skill to an ordinary curated one. Honoured only where memory writes --
    // the global skills/ and the worktree root's .minimal/skills/: anywhere
    // else in the repository (.claude/skills/, .agents/skills/, a
    // subdirectory's .minimal/skills/) the flag is a claim the repository
    // makes, and the skill is not learned.
    bool learned = false;
    // The entry lies where `learned` is honoured (the global skills/, the
    // worktree root's .minimal/skills/). A skill there that failed to
    // load may be a learned one its frontmatter no longer says is, so it is
    // judged by the writer's visibility as a learned one is.
    bool learned_root = false;
    bool loaded = false;
    std::string load_error;  // reason when !loaded
};

// The resident cost of a skill library is its frontmatter, nothing more: a
// scan reads only frontmatter, and bodies are read lazily by LoadBody(), on
// invocation. That is what makes a large skills/ directory cheap to have.
//
// Project-local overlay: alongside the global config_dir scan, the *For()
// methods merge an overlay scanned from a session's project directories
// (ProjectDirs, nearest git worktree root included) -- <dir>/.minimal/skills/,
// <dir>/.claude/skills/, <dir>/.agents/skills/ per directory, with the
// Claude-compatible paths so a project can carry one skill library for every
// agent harness that reads it. The nearest directory wins on a name collision,
// and a project skill shadows a global one of the same name. A project overlay
// can only be discovered per session -- project_root is a SESSION property --
// so it is built lazily per canonical root and cached.
//
// Skills appear while the server runs (the memory plugin saves learned ones,
// an operator drops one in), so every cached scan -- global and per root --
// carries the mtimes and permissions of what it read: each scanned skills/
// directory (absent included, so a first skill creating it is seen) and each
// SKILL.md. A lookup re-stats those and rescans on any difference, logging
// the rescan's broken skills the way Load() logs the first scan's. That is a handful of stats per
// lookup, and it keeps the plugins decoupled: nothing has to tell the registry.
//
// Thread-safety: every view sits behind one mutex and lookups return COPIES --
// a rescan replaces the cached vectors, so a pointer into them would dangle
// under a concurrent session.
class SkillRegistry {
public:
    // Scans config_dir/skills/. Never throws for individual candidate problems:
    // each becomes an entry with loaded=false and a reason. A missing skills/
    // directory is normal (skills are off unless a preset opts in) and yields
    // an empty registry; one that exists but cannot be read yields an empty
    // registry AND a scan_error(). Dotfiles are skipped -- .DS_Store is not a
    // broken skill. Entries come back sorted by name, so any consumer that
    // iterates All() is deterministic without re-sorting.
    static SkillRegistry Load(std::filesystem::path config_dir);

    // The project-local overlay is only consulted for roots `trust` allows; the
    // others see the global view, exactly as an empty project_root would. Null
    // (the default) applies no gate. Startup only: call before the registry is
    // shared; `trust` must outlive it.
    void SetProjectTrust(const config::ProjectTrustQuery* trust) { trust_ = trust; }

    std::vector<SkillMeta> All() const;

    // Non-empty when skills/ exists but could not be scanned. Distinct from an
    // empty registry, which is the normal "no skills configured" state -- a
    // permissions problem must not look like a deliberate absence.
    std::string scan_error() const;

    // nullopt when no candidate exists under that name at all; a value
    // (possibly !loaded) otherwise. Callers that need the failure reason use
    // this rather than LoadBody(), which reports only nullopt.
    std::optional<SkillMeta> Find(std::string_view name) const;

    // The lazy read: parses and returns the SKILL.md body, frontmatter stripped.
    // nullopt when the skill is unknown, not loaded, or unreadable at call time.
    std::optional<std::string> LoadBody(std::string_view name) const;

    // --- project-local overlay -------------------------------------------------
    // An empty project_root means "no project scope" and degenerates to the
    // global view. AllFor() is global ∪ overlay, project shadowing global.

    // Sorted by name; deterministic, so a system-prompt listing built from it
    // is stable inside the cached prefix.
    std::vector<SkillMeta> AllFor(const std::filesystem::path& project_root) const;

    // Overlay first, then global: the nearest declaration wins.
    std::optional<SkillMeta> FindFor(const std::filesystem::path& project_root,
                                     std::string_view name) const;

    std::optional<std::string> LoadBodyFor(const std::filesystem::path& project_root,
                                           std::string_view name) const;

    // Every declaration of `name` for `project_root`, nearest first: the
    // overlay's, then those it shadows in walk order, then the global one.
    // FindFor is the first. For a consumer that passes over a declaration
    // (one a preset does not see) to the next, as if it were not there.
    std::vector<SkillMeta> DeclarationsFor(const std::filesystem::path& project_root,
                                           std::string_view name) const;
    // Every name's, from one scan: each name's declarations in that order
    // (AllFor keeps the first of each).
    std::vector<SkillMeta> DeclarationsFor(const std::filesystem::path& project_root) const;

    // The body of the skill `meta` describes (LoadBody's read), for a
    // declaration DeclarationsFor chose rather than the nearest.
    static std::optional<std::string> LoadBodyOf(const SkillMeta& meta);

    // The directories skills load from for `project_root`, for the reads a
    // loaded skill points at (its sibling files): <config dir>/skills, and
    // the overlay's directories only for a root the trust gate allows --
    // exactly where AllFor() looks.
    std::vector<std::filesystem::path> ReadRootsFor(
        const std::filesystem::path& project_root) const;

    // How many project overlays are cached (at most kMaxCachedOverlays):
    // observable so a test can see the bound hold.
    std::size_t CachedOverlays() const {
        std::lock_guard<std::mutex> lock(cache_->mu);
        return cache_->overlays.size();
    }

    // What one scan read, for the staleness check: a path, its mtime, its
    // permissions (a chmod moves no mtime) and a regular file's size (an
    // edit within one coarse mtime tick still changes it, most of the time);
    // nullopt = absent or unreadable when scanned.
    struct Stamp {
        std::filesystem::path path;
        std::optional<std::filesystem::file_time_type> mtime;
        std::optional<std::filesystem::perms> perms;
        std::optional<std::uintmax_t> size;
    };

private:
    struct View {
        std::vector<SkillMeta> skills;  // sorted by name
        std::vector<SkillMeta> shadowed;  // overlay only: nearer ones hide these, walk order
        std::vector<Stamp> stamps;
        std::string scan_error;         // global view only
    };
    // Heap-held through Load()'s by-value return: a mutex is neither movable
    // nor copyable, so a direct member would delete the move Load() needs.
    struct Cache {
        std::mutex mu;
        View global;
        // Overlays keyed on the canonical root's STRING, not the path: hashing a
        // std::filesystem::path relies on the std::hash<path> specialization
        // added by LWG 3657, which not every standard library shipped when
        // marked; a string key needs nothing beyond the base standard.
        std::unordered_map<std::string, View> overlays;
    };

    // Both under cache_->mu: refresh a stale view, then use it.
    const View& GlobalLocked() const;
    const View& OverlayLocked(const std::filesystem::path& project_root) const;

    // True when `project_root` has a project scope AND it may be loaded.
    bool ProjectScoped(const std::filesystem::path& project_root) const;

    std::filesystem::path config_dir_;
    const config::ProjectTrustQuery* trust_ = nullptr;
    mutable std::unique_ptr<Cache> cache_ = std::make_unique<Cache>();
};

// What keeps a skill out of `project_root`'s listing, one line each: an
// unreadable skills/ directory, and each skill that did not load, with its
// reason. What /reload shows, so an edit that broke a skill says why.
std::vector<std::string> SkillProblems(const SkillRegistry& registry,
                                       const std::filesystem::path& project_root);

// How many project skills trusting `project_root` would load, for the trust
// prompt (so it ignores trust, and is not cached): the overlay's walk and
// name rules (dot entries skipped, the first entry seen takes a name), each
// name counted when its entry is a directory with a regular SKILL.md within
// the config-file size cap. Stats only, never a read or a parse: a SKILL.md
// whose frontmatter would fail to load still counts. A project skill that
// shadows a global one counts, though trust replaces that skill rather than
// adding one.
std::size_t CountProjectSkills(const std::filesystem::path& project_root);

}  // namespace minimal::skills

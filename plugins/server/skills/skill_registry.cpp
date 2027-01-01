#include "skill_registry.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/project_dirs.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/common/policy.hpp"
#include "policy.hpp"

namespace minimal::skills {
namespace {

// A skill's frontmatter+body is prose, not a data file -- kilobytes, not
// megabytes. Skills, like agent presets, are UNTRUSTED content (project-local
// skills/ directories are walked the same way agents/ is), and a `preload`
// skill's body is inlined verbatim into the system prompt on every session
// start, so an oversized file is not just a slow parse -- it is unbounded
// prompt-cache-busting content shipped to the model on every turn
// (common::kMaxConfigFileBytes).

// nullopt distinguishes "could not read" from "read an empty file". Collapsing
// the two made an unreadable SKILL.md report "missing frontmatter block", which
// sends the operator (and, via SkillTool, the model) to fix frontmatter that was
// never the problem. An oversized file gets the same "could not read" nullopt --
// every call site already has a skip-and-log (or demote-to-on-demand) path for
// it, so this needs no new error shape.
std::optional<std::string> ReadFile(const std::filesystem::path& path) {
    common::ReadFileResult result = common::ReadFile(path, common::kMaxConfigFileBytes);
    if (!result.ok()) return std::nullopt;
    return std::move(result.contents);
}

// A description goes into the system prompt as one bullet per skill. Embedded
// newlines -- easy to produce with `description: |` -- would break that
// structure inside the cached prefix, so they are folded here rather than
// rejected: the content is fine, only its shape is wrong for the listing.
std::string SingleLine(std::string text) {
    for (char& c : text) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    std::string out;
    out.reserve(text.size());
    bool pending_space = false;
    for (const char c : text) {
        if (c == ' ') {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) out += ' ';
        pending_space = false;
        out += c;
    }
    return out;
}

// Whether `path`, every link resolved, still lies inside `boundary` (a
// canonical directory). A project is untrusted content: a tracked symlink in
// its skills tree must not make the overlay read, or ReadRootsFor open, a
// directory outside the repository -- `.claude/skills -> /` would otherwise
// make all of / a read root. A link that stays inside (`.claude/skills ->
// ../.agents/skills`) is fine. A path that does not exist yet resolves
// lexically, so an absent .minimal/skills stays a root.
bool StaysInside(const std::filesystem::path& path, const std::filesystem::path& boundary) {
    std::error_code ec;
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(path, ec);
    if (ec) return false;
    return std::mismatch(boundary.begin(), boundary.end(), resolved.begin(), resolved.end())
               .first == boundary.end();
}

// A link to nothing: it stats as absent (with ENOENT or no error, by
// library), which would read as "no such entry" -- said as itself. A loop
// (ELOOP) is a stat failure of its own, not this.
bool IsDanglingLink(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_symlink(path, ec)) return false;
    const auto type = std::filesystem::status(path, ec).type();
    return type == std::filesystem::file_type::not_found &&
           (!ec || ec == std::errc::no_such_file_or_directory);
}

// `*` and `@...` are the access selectors' names (`*`, `@learned`): a skill
// under one would be governed by the selector, not by its own entry.
bool IsReservedSkillName(std::string_view name) { return name == "*" || name.starts_with('@'); }

// Evaluates one candidate under skills/. Never throws: every failure mode
// becomes an entry with loaded=false and the reason a human (or the model, via
// SkillTool) can act on. A project candidate carries its repository's
// `boundary`; a global one (the operator's own config dir) has none.
SkillMeta LoadCandidate(const std::filesystem::path& candidate,
                        const std::filesystem::path* boundary) {
    SkillMeta meta;
    meta.name = candidate.filename().string();
    // Where the declaration's SKILL.md is (or would be), set before any
    // check can fail: a declaration that does not load still takes its name,
    // and SkillNames::Find answers with this path for it.
    const std::filesystem::path skill_md = candidate / "SKILL.md";
    meta.body_path = skill_md;

    // The name is a listing line and a permission subject: a directory name
    // holding a newline or an escape would add lines of its own. Kept,
    // folded, so the problem is named.
    if (std::string folded = common::FoldControls(meta.name); folded != meta.name) {
        meta.load_error = common::ScrubUtf8(meta.name) != meta.name
                              ? "the directory name is not valid UTF-8"
                              : "the directory name holds a control character";
        meta.name = std::move(folded);
        return meta;
    }
    if (IsReservedSkillName(meta.name)) {
        meta.load_error = "the name is reserved: `*` and names starting with `@` select skills "
                          "in permissions";
        return meta;
    }

    // The error_code overloads, not the throwing ones: this function is
    // documented never to throw, and the throwing overloads turn an unreadable
    // parent directory into a filesystem_error straight out of the loader.
    // The Load() below already had the right shape.
    // A stat that FAILED (ELOOP, EACCES) is reported as itself: folding it
    // into the shape errors sent the operator to fix a layout that was fine.
    std::error_code ec;
    if (IsDanglingLink(candidate)) {
        meta.load_error = "the skill directory is a link to nothing";
        return meta;
    }
    const bool is_dir = std::filesystem::is_directory(candidate, ec);
    if (ec) {
        meta.load_error = "cannot stat the skill directory: " + ec.message();
        return meta;
    }
    if (!is_dir) {
        meta.load_error = "expected a skill directory containing SKILL.md, found a file";
        return meta;
    }

    if (IsDanglingLink(skill_md)) {
        meta.load_error = "SKILL.md is a link to nothing";
        return meta;
    }
    const bool is_file = std::filesystem::is_regular_file(skill_md, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        meta.load_error = "cannot stat SKILL.md: " + ec.message();
        return meta;
    }
    if (!is_file) {
        meta.load_error = "no SKILL.md in directory";
        return meta;
    }
    if (boundary != nullptr && !StaysInside(skill_md, *boundary)) {
        meta.load_error = "links outside the project";
        return meta;
    }

    // Why it did not read, as the reader says it: too large is not a
    // permissions problem.
    common::ReadFileResult read = common::ReadFile(skill_md, common::kMaxConfigFileBytes);
    if (!read.ok()) {
        meta.load_error =
            read.status == common::ReadFileResult::Status::kTooLarge
                ? "SKILL.md is over " + std::to_string(common::kMaxConfigFileBytes / common::kKiB) +
                      " KiB"
                : "SKILL.md could not be read (check permissions)";
        return meta;
    }
    const std::optional<std::string> contents = std::move(read.contents);

    config::ParsedFrontmatter parsed;
    try {
        parsed = config::parse_frontmatter_markdown(*contents);
    } catch (const std::exception& e) {
        meta.load_error = std::string("frontmatter parse error: ") + e.what();
        return meta;
    }

    const YAML::Node& node = parsed.frontmatter;
    if (!node || !node.IsMap()) {
        meta.load_error = "missing frontmatter block";
        return meta;
    }

    // The directory name is the identity. A frontmatter `name` is optional but,
    // when present, must agree -- a disagreement means allowed_skills entries,
    // the listing, and the file would each name the skill differently. A
    // non-scalar `name` is an error rather than a silent skip: skipping would
    // bypass the very check that keeps those three in agreement.
    const YAML::Node declared = node["name"];
    if (declared) {
        if (!declared.IsScalar()) {
            meta.load_error = "frontmatter field 'name' must be a string";
            return meta;
        }
        if (declared.as<std::string>() != meta.name) {
            meta.load_error = "frontmatter name '" + declared.as<std::string>() +
                              "' does not match '" + meta.name + "'";
            return meta;
        }
    }

    const YAML::Node description = node["description"];
    if (!description || !description.IsScalar()) {
        meta.load_error = "missing required frontmatter field: description";
        return meta;
    }

    meta.description = SingleLine(description.as<std::string>());
    if (meta.description.size() > kMaxSkillDescriptionBytes) {
        std::size_t cut = kMaxSkillDescriptionBytes;
        while (cut > 0 && common::IsUtf8Continuation(meta.description[cut])) --cut;
        meta.description.resize(cut);
        meta.description += "…";
    }
    if (meta.description.empty()) {
        meta.load_error = "missing required frontmatter field: description";
        return meta;
    }

    // A malformed flag is an error, not "false": a learned skill read as
    // curated would leave the memory budget and escape `@learned` policy.
    if (const YAML::Node learned = node["learned"]) {
        bool value = false;
        if (!learned.IsScalar() || !YAML::convert<bool>::decode(learned, value)) {
            meta.load_error = "frontmatter field 'learned' must be true or false";
            return meta;
        }
        meta.learned = value;
    }
    meta.loaded = true;
    return meta;
}

// Iterates one skills/ directory, appending a candidate per direct entry. Never
// throws; a directory that cannot be read reports false with the reason -- the
// caller decides whether that is a startup scan_error_ (global) or a logged
// warning (project overlay).
// What a stamp records of `path`: its mtime (an added, removed or edited
// entry) and its permissions -- a chmod changes no mtime, and a skill first
// scanned unreadable must be rescanned once it is fixed. nullopt = absent or
// not stat-able.
SkillRegistry::Stamp StampOf(const std::filesystem::path& path) {
    SkillRegistry::Stamp stamp{path, std::nullopt, std::nullopt, std::nullopt};
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::exists(status)) return stamp;
    stamp.perms = status.permissions();
    const auto time = std::filesystem::last_write_time(path, ec);
    if (!ec) stamp.mtime = time;
    if (std::filesystem::is_regular_file(status)) {
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec) stamp.size = size;
    }
    return stamp;
}

void AddStamp(const std::filesystem::path& path, std::vector<SkillRegistry::Stamp>& stamps) {
    stamps.push_back(StampOf(path));
}

bool Fresh(const std::vector<SkillRegistry::Stamp>& stamps) {
    return std::all_of(stamps.begin(), stamps.end(), [](const SkillRegistry::Stamp& stamp) {
        const auto now = StampOf(stamp.path);
        return now.mtime == stamp.mtime && now.perms == stamp.perms && now.size == stamp.size;
    });
}

// A scan's diagnostics, logged once per scan -- the registration-time one and
// every rescan a change triggers -- so a skills directory that breaks while
// the server runs is not silent to the operator.
void LogDiagnostics(const std::vector<SkillMeta>& skills, const std::string& scan_error) {
    auto& log = common::DefaultLogger();
    if (!scan_error.empty()) log.warn("skills: {}", scan_error);
    for (const auto& meta : skills) {
        if (!meta.loaded) log.warn("skill '{}' not loaded: {}", meta.name, meta.load_error);
    }
}

// The caller has already stamped `skills_dir` itself; this stamps each
// candidate's SKILL.md, so an edited skill (a re-saved description, a dropped
// `learned:` line) is a rescan too.
bool ScanSkillsDir(const std::filesystem::path& skills_dir, std::vector<SkillMeta>& out,
                   std::vector<SkillRegistry::Stamp>& stamps, std::string& error,
                   const std::filesystem::path* boundary) {
    std::error_code ec;
    std::filesystem::directory_iterator it(skills_dir, ec);
    if (ec) {
        error = "cannot read " + skills_dir.string() + ": " + ec.message();
        return false;
    }

    for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            error = "stopped scanning " + skills_dir.string() + ": " + ec.message();
            return false;
        }
        // Dotfiles are never skills. Without this every macOS config directory
        // that has been opened in Finder reports .DS_Store as a broken skill,
        // and a startup check that always complains is one nobody reads. A
        // non-dot stray (skills/foo.md) still gets its error: that is a real
        // mistake worth naming.
        const std::string name = it->path().filename().string();
        if (!name.empty() && name.front() == '.') continue;

        // Stamped BEFORE the read: an edit landing between the two then
        // leaves a stamp older than the file, and the next lookup rescans.
        // Stamped after, the new mtime vouched for the old bytes for good.
        AddStamp(it->path() / "SKILL.md", stamps);
        out.push_back(LoadCandidate(it->path(), boundary));
    }
    // A failed increment leaves the iterator at end, so the loop exits before
    // its own check: the listing is cut short, not complete.
    if (ec) {
        error = "stopped scanning " + skills_dir.string() + ": " + ec.message();
        return false;
    }
    return true;
}

}  // namespace

namespace {

bool ByName(const SkillMeta& a, const SkillMeta& b) { return a.name < b.name; }

// config_dir/skills/. An absent skills/ is normal and silent. One that exists
// but cannot be stat'd or read is not: without this distinction a permissions
// problem produces an empty registry indistinguishable from "no skills
// configured", and the operator gets no signal at all. is_directory() reports
// ENOENT through `ec` rather than a clean false, so "absent" is filtered out
// explicitly -- otherwise the common, correct case of having no skills at all
// raises a warning, the same false alarm the dotfile skip exists to prevent.
void ScanGlobal(const std::filesystem::path& config_dir, std::vector<SkillMeta>& skills,
                std::vector<SkillRegistry::Stamp>& stamps, std::string& scan_error) {
    const std::filesystem::path skills_dir = config_dir / "skills";
    AddStamp(skills_dir, stamps);
    if (IsDanglingLink(skills_dir)) {
        scan_error = skills_dir.string() + " is a link to nothing";
        return;
    }
    std::error_code ec;
    const bool is_dir = std::filesystem::is_directory(skills_dir, ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) return;
    if (ec) {
        scan_error = "cannot stat " + skills_dir.string() + ": " + ec.message();
        return;
    }
    if (!is_dir) {
        // There, but no directory: not the same as no skills configured.
        scan_error = skills_dir.string() + " is not a directory";
        return;
    }
    std::string error;
    if (!ScanSkillsDir(skills_dir, skills, stamps, error, nullptr)) scan_error = error;
    for (auto& meta : skills) meta.learned_root = true;
    std::sort(skills.begin(), skills.end(), ByName);
}

// The body of a loaded skill, frontmatter stripped. A read or parse failure
// is nullopt, never an empty body: that would hand the model a
// successful-looking skill with no instructions in it.
std::optional<std::string> ReadSkillBody(const std::optional<SkillMeta>& meta) {
    if (!meta || !meta->loaded) return std::nullopt;
    const std::optional<std::string> contents = ReadFile(meta->body_path);
    if (!contents) return std::nullopt;
    try {
        return config::parse_frontmatter_markdown(*contents).body;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<SkillMeta> FindIn(const std::vector<SkillMeta>& skills, std::string_view name) {
    for (const auto& meta : skills) {
        if (meta.name == name) return meta;
    }
    return std::nullopt;
}

// The directories scanned for skills within one project directory, in
// preference order. The project-local dir's skills/ is minimal's own (where
// memory writes learned skills); the others are the Claude- and
// agent-compatible locations, so a project keeps one skill library for every
// harness that reads it. (ScanSkillsDir's dotfile rule applies to ENTRIES of
// a scanned directory, never to these explicit names.)
std::array<std::filesystem::path, 3> ProjectSkillDirs(const std::filesystem::path& dir) {
    return {common::ProjectLocalDir(dir) / "skills", dir / ".claude" / "skills",
            dir / ".agents" / "skills"};
}

// The repository a project's skills must stay inside: the outermost project
// directory (the git worktree root when there is one; dirs() is canonical).
std::filesystem::path ProjectBoundary(const config::ProjectDirs& dirs) {
    return dirs.dirs().empty() ? std::filesystem::path{} : dirs.dirs().back();
}

std::filesystem::path CanonicalPath(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    if (ec) canonical = path;
    return canonical;
}

// Every project skill the walk finds, nearest directory winning: the first
// occurrence of a name in walk order survives, and a shadowed duplicate is
// logged and kept, in walk order, in `shadowed` (DeclarationsFor). Runs once
// per root and again only when a stamp changed, so the warnings are once per
// change, not once per call. Every candidate directory is stamped, present
// or not: the first saved skill CREATES .minimal/skills/.
std::vector<SkillMeta> BuildOverlay(const config::ProjectDirs& dirs,
                                    std::vector<SkillRegistry::Stamp>& stamps,
                                    std::vector<SkillMeta>& shadowed) {
    std::vector<SkillMeta> overlay;
    std::unordered_map<std::string, std::size_t> index;
    const std::filesystem::path boundary = ProjectBoundary(dirs);
    for (const auto& dir : dirs.dirs()) {
        const auto skills_dirs = ProjectSkillDirs(dir);
        for (const auto& skills_dir : skills_dirs) {
            AddStamp(skills_dir, stamps);
            // Absent is normal; anything else that is no directory is said,
            // as the global one is.
            if (IsDanglingLink(skills_dir)) {
                common::DefaultLogger().warn(
                    "project skills path {} is a link to nothing; not scanned",
                    skills_dir.string());
                continue;
            }
            std::error_code ec;
            const auto type = std::filesystem::status(skills_dir, ec).type();
            if (type == std::filesystem::file_type::not_found) continue;
            if (ec) {
                common::DefaultLogger().warn("cannot stat project skills path {}: {}; not scanned",
                                             skills_dir.string(), ec.message());
                continue;
            }
            if (type != std::filesystem::file_type::directory) {
                common::DefaultLogger().warn(
                    "project skills path {} is not a directory; not scanned",
                    skills_dir.string());
                continue;
            }
            if (!StaysInside(skills_dir, boundary)) {
                common::DefaultLogger().warn("project skills directory {} links outside the "
                                             "project; not scanned",
                                             skills_dir.string());
                continue;
            }

            std::vector<SkillMeta> found;
            std::string error;
            if (!ScanSkillsDir(skills_dir, found, stamps, error, &boundary)) {
                // A project directory that cannot be read is a warning, not a
                // fatal scan error: the session must still start, and the
                // operator gets the reason either way.
                common::DefaultLogger().warn("project skills scan failed: {}", error);
                continue;
            }
            // `learned: true` is the memory plugin's mark, and it writes only
            // to the worktree root's .minimal/skills/: a skill elsewhere in the
            // repository (a subdirectory's .minimal/ included) claiming it is
            // one the repository shipped, and gets no `@learned` access.
            for (auto& meta : found) {
                meta.learned_root = skills_dir == skills_dirs.front() && dir == boundary;
                if (!meta.learned_root) meta.learned = false;
            }
            for (auto& meta : found) {
                auto [it, inserted] = index.try_emplace(meta.name, overlay.size());
                if (inserted) {
                    overlay.push_back(std::move(meta));
                } else {
                    common::DefaultLogger().warn(
                        "project skill '{}' from {} is shadowed by a nearer directory",
                        meta.name, meta.body_path.string());
                    shadowed.push_back(std::move(meta));
                }
            }
        }
    }
    std::sort(overlay.begin(), overlay.end(), ByName);
    LogDiagnostics(overlay, "");
    return overlay;
}

// Whether a candidate the overlay would scan has what LoadCandidate needs
// before it reads anything: a directory holding a regular SKILL.md that
// ReadFile's cap would not refuse. Stats only.
bool HasLoadableShape(const std::filesystem::path& candidate,
                      const std::filesystem::path& boundary) {
    std::error_code ec;
    if (!std::filesystem::is_directory(candidate, ec) || ec) return false;
    const std::filesystem::path skill_md = candidate / "SKILL.md";
    if (!std::filesystem::is_regular_file(skill_md, ec) || ec) return false;
    if (!StaysInside(skill_md, boundary)) return false;
    const std::uintmax_t size = std::filesystem::file_size(skill_md, ec);
    return !ec && size <= common::kMaxConfigFileBytes;
}

}  // namespace

std::size_t CountProjectSkills(const std::filesystem::path& project_root) {
    // The trust prompt calls this before the operator has trusted the
    // repository -- on every client start and every session in an undecided
    // project -- and the describe_project_content contract is a directory
    // walk: no repository-shipped SKILL.md is read or its YAML parsed here.
    // Otherwise it is BuildOverlay's walk: the same directories in the same
    // order, dot entries skipped, a directory that cannot be read through
    // contributing nothing, and the first entry seen taking a name even when
    // it is no skill (so it hides a farther one, as in a session). A name
    // counts when that entry has a skill's shape and the name is not
    // reserved (IsReservedSkillName: it never loads). What stats cannot see:
    // a SKILL.md whose frontmatter would not load, or that cannot be read,
    // counts here though trust would not load it.
    std::unordered_set<std::string> seen;
    std::size_t count = 0;
    // Named: dirs() returns a reference into the ProjectDirs, which a
    // temporary in the range-for would not keep alive.
    const config::ProjectDirs project(project_root);
    const std::filesystem::path boundary = ProjectBoundary(project);
    for (const auto& dir : project.dirs()) {
        for (const auto& skills_dir : ProjectSkillDirs(dir)) {
            if (!StaysInside(skills_dir, boundary)) continue;
            std::vector<std::filesystem::path> entries;
            std::error_code ec;
            std::filesystem::directory_iterator it(skills_dir, ec);
            for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (!name.empty() && name.front() != '.') entries.push_back(it->path());
            }
            if (ec) continue;
            for (const auto& entry : entries) {
                // A reserved name takes its place like any entry, and never
                // loads.
                if (seen.insert(entry.filename().string()).second &&
                    !IsReservedSkillName(entry.filename().string()) &&
                    HasLoadableShape(entry, boundary)) {
                    ++count;
                }
            }
        }
    }
    return count;
}

SkillRegistry SkillRegistry::Load(std::filesystem::path config_dir) {
    SkillRegistry registry;
    registry.config_dir_ = std::move(config_dir);
    View& global = registry.cache_->global;
    ScanGlobal(registry.config_dir_, global.skills, global.stamps, global.scan_error);
    LogDiagnostics(global.skills, global.scan_error);
    common::DefaultLogger().info("skills: {} found", global.skills.size());
    return registry;
}

const SkillRegistry::View& SkillRegistry::GlobalLocked() const {
    View& global = cache_->global;
    if (!Fresh(global.stamps)) {
        global = View{};
        ScanGlobal(config_dir_, global.skills, global.stamps, global.scan_error);
        LogDiagnostics(global.skills, global.scan_error);
    }
    return global;
}

const SkillRegistry::View& SkillRegistry::OverlayLocked(
    const std::filesystem::path& project_root) const {
    const std::string key = CanonicalPath(project_root).string();
    if (cache_->overlays.size() >= kMaxCachedOverlays && !cache_->overlays.contains(key)) {
        cache_->overlays.clear();
    }
    auto [it, inserted] = cache_->overlays.try_emplace(key);
    if (inserted || !Fresh(it->second.stamps)) {
        View view;
        view.skills = BuildOverlay(config::ProjectDirs(project_root), view.stamps, view.shadowed);
        it->second = std::move(view);
    }
    return it->second;
}

std::vector<SkillMeta> SkillRegistry::All() const {
    std::lock_guard<std::mutex> lock(cache_->mu);
    return GlobalLocked().skills;
}

std::string SkillRegistry::scan_error() const {
    std::lock_guard<std::mutex> lock(cache_->mu);
    return GlobalLocked().scan_error;
}

std::optional<SkillMeta> SkillRegistry::Find(std::string_view name) const {
    std::lock_guard<std::mutex> lock(cache_->mu);
    return FindIn(GlobalLocked().skills, name);
}

std::optional<std::string> SkillRegistry::LoadBody(std::string_view name) const {
    return ReadSkillBody(Find(name));
}

bool SkillRegistry::ProjectScoped(const std::filesystem::path& project_root) const {
    return !project_root.empty() && (trust_ == nullptr || trust_->Allows(project_root));
}

std::vector<std::filesystem::path> SkillRegistry::ReadRootsFor(
    const std::filesystem::path& project_root) const {
    std::vector<std::filesystem::path> roots{config_dir_ / "skills"};
    if (!ProjectScoped(project_root)) return roots;
    const config::ProjectDirs project(project_root);
    const std::filesystem::path boundary = ProjectBoundary(project);
    for (const auto& dir : project.dirs()) {
        for (auto& skills_dir : ProjectSkillDirs(dir)) {
            // A root lifts the outside-project ask for every read under it,
            // so one that links out of the repository is never handed out.
            if (StaysInside(skills_dir, boundary)) roots.push_back(std::move(skills_dir));
        }
    }
    return roots;
}

std::vector<std::string> SkillProblems(const SkillRegistry& registry,
                                       const std::filesystem::path& project_root) {
    std::vector<std::string> problems;
    if (const std::string error = registry.scan_error(); !error.empty()) {
        problems.push_back("the skills directory could not be read: " + error);
    }
    for (const auto& skill : registry.AllFor(project_root)) {
        if (!skill.loaded) problems.push_back("skill '" + skill.name + "' not loaded: " +
                                              skill.load_error);
    }
    return problems;
}

std::vector<SkillMeta> SkillRegistry::AllFor(const std::filesystem::path& project_root) const {
    if (!ProjectScoped(project_root)) return All();
    std::lock_guard<std::mutex> lock(cache_->mu);
    std::vector<SkillMeta> merged = GlobalLocked().skills;
    for (const auto& meta : OverlayLocked(project_root).skills) {
        auto found = std::find_if(merged.begin(), merged.end(), [&meta](const SkillMeta& global) {
            return global.name == meta.name;
        });
        if (found != merged.end()) {
            *found = meta;  // project shadows global
        } else {
            merged.push_back(meta);
        }
    }
    std::sort(merged.begin(), merged.end(), ByName);
    return merged;
}

std::optional<SkillMeta> SkillRegistry::FindFor(const std::filesystem::path& project_root,
                                                std::string_view name) const {
    if (!ProjectScoped(project_root)) return Find(name);
    std::lock_guard<std::mutex> lock(cache_->mu);
    if (auto meta = FindIn(OverlayLocked(project_root).skills, name)) return meta;
    return FindIn(GlobalLocked().skills, name);
}

std::optional<std::string> SkillRegistry::LoadBodyFor(const std::filesystem::path& project_root,
                                                      std::string_view name) const {
    return ReadSkillBody(FindFor(project_root, name));
}

std::vector<SkillMeta> SkillRegistry::DeclarationsFor(const std::filesystem::path& project_root,
                                                      std::string_view name) const {
    std::vector<SkillMeta> out;
    std::lock_guard<std::mutex> lock(cache_->mu);
    if (ProjectScoped(project_root)) {
        const View& overlay = OverlayLocked(project_root);
        if (auto meta = FindIn(overlay.skills, name)) out.push_back(std::move(*meta));
        for (const auto& meta : overlay.shadowed) {
            if (meta.name == name) out.push_back(meta);
        }
    }
    if (auto meta = FindIn(GlobalLocked().skills, name)) out.push_back(std::move(*meta));
    return out;
}

std::vector<SkillMeta> SkillRegistry::DeclarationsFor(
    const std::filesystem::path& project_root) const {
    std::vector<SkillMeta> out;
    std::lock_guard<std::mutex> lock(cache_->mu);
    if (ProjectScoped(project_root)) {
        const View& overlay = OverlayLocked(project_root);
        out = overlay.skills;
        out.insert(out.end(), overlay.shadowed.begin(), overlay.shadowed.end());
    }
    const auto& global = GlobalLocked().skills;
    out.insert(out.end(), global.begin(), global.end());
    return out;
}

std::optional<std::string> SkillRegistry::LoadBodyOf(const SkillMeta& meta) {
    return ReadSkillBody(meta);
}

}  // namespace minimal::skills

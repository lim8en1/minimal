#include "memory_files.hpp"

#include <algorithm>
#include <optional>
#include <string_view>
#include <system_error>
#include <tuple>

#include <yaml-cpp/yaml.h>

#include "minimal/agent/policy.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/config/frontmatter.hpp"
#include "policy.hpp"

namespace minimal::memory {

static_assert(static_cast<std::size_t>(kMaxBodyBytes) * 2 <= common::kMaxConfigFileBytes,
              "an entry's body and frontmatter must fit the read cap");

namespace {

// Folds newlines and runs of whitespace into single spaces: a description is
// one line wherever it renders.
std::string OneLine(std::string_view text) {
    std::string out;
    bool space = false;
    // Every control character (an ESC, a C1 CSI) reads as a space first:
    // the line reaches a terminal as well as the model.
    for (const char c : common::FoldControls(text)) {
        if (c == ' ') {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

std::optional<config::ParsedFrontmatter> ReadMarkdown(const std::filesystem::path& path,
                                                      std::string& error) {
    common::ReadFileResult read = common::ReadFile(path, common::kMaxConfigFileBytes);
    if (!read.ok()) {
        error = "cannot be read";
        return std::nullopt;
    }
    try {
        auto parsed = config::parse_frontmatter_markdown(read.contents);
        if (!parsed.frontmatter || !parsed.frontmatter.IsMap()) {
            error = "missing frontmatter block";
            return std::nullopt;
        }
        return parsed;
    } catch (const std::exception& e) {
        error = "frontmatter parse error: " +
                common::TruncateCodePoints(OneLine(e.what()), kMaxDescriptionChars);
        return std::nullopt;
    }
}

// A scalar string field, or "" when absent or not a scalar.
std::string Field(const YAML::Node& node, const char* key) {
    const YAML::Node value = node[key];
    return value && value.IsScalar() ? value.as<std::string>() : std::string();
}

// nullopt = absent; error set = present but not a boolean.
std::optional<bool> BoolField(const YAML::Node& node, const char* key, std::string& error) {
    const YAML::Node value = node[key];
    if (!value) return std::nullopt;
    bool out = false;
    if (!value.IsScalar() || !YAML::convert<bool>::decode(value, out)) {
        error = std::string("frontmatter field '") + key + "' must be true or false";
        return std::nullopt;
    }
    return out;
}

// The name comes from the file name and is spliced into the context as is:
// a hand-made file's control bytes would break the section's lines. The
// entry keeps its folded name -- it is still listed, and forgotten, by it --
// and is broken. True: it was folded.
bool FoldName(Entry& entry) {
    std::string folded = common::FoldControls(entry.name);
    if (folded == entry.name) return false;
    entry.name = std::move(folded);
    entry.error = "the file name holds a control character";
    return true;
}

// Fills name/description/body; sets entry.error on any problem.
void ParseCommon(Entry& entry, const config::ParsedFrontmatter& parsed) {
    if (FoldName(entry)) return;
    const std::string declared = Field(parsed.frontmatter, "name");
    if (!declared.empty() && declared != entry.name) {
        // Shown in the view and to the model: one bounded line, as the
        // description is.
        entry.error = "frontmatter name '" +
                      common::TruncateCodePoints(OneLine(declared), kMaxNameChars) +
                      "' does not match the file name";
        return;
    }
    // To the length memory_save allows: a hand-made file's description is
    // one line in the section, the view and the skill listing too.
    entry.description = common::TruncateCodePoints(
        OneLine(Field(parsed.frontmatter, "description")), kMaxDescriptionChars);
    if (entry.description.empty()) {
        entry.error = "missing frontmatter field: description";
        return;
    }
    entry.body = parsed.body;
}

// A scan keeps only the bodies the section shows, a pinned fact's: 512
// entries a folder, each up to the read cap, are not held for a listing.
void DropUnshownBody(Entry& entry) {
    if (!entry.error.empty()) return;
    entry.preview = Preview(entry.body);
    if (entry.type == EntryType::kFact && entry.pinned) return;
    std::string().swap(entry.body);
    entry.body_loaded = false;
}

Entry LoadFact(const std::filesystem::path& path, Scope scope) {
    Entry entry;
    entry.type = EntryType::kFact;
    entry.scope = scope;
    entry.name = path.stem().string();
    entry.path = path;
    // Before the read: a file that cannot be read is listed by its name too.
    if (FoldName(entry)) return entry;
    const auto parsed = ReadMarkdown(path, entry.error);
    if (!parsed) return entry;
    ParseCommon(entry, *parsed);
    if (!entry.error.empty()) return entry;
    if (const auto pinned = BoolField(parsed->frontmatter, "pinned", entry.error)) {
        entry.pinned = *pinned;
    }
    DropUnshownBody(entry);
    return entry;
}

// nullopt: not a learned skill (a curated one, or not a skill at all) -- not
// memory's to show or touch (the scan cap still counts its directory: see
// ScanSkills).
std::optional<Entry> LoadLearnedSkill(const std::filesystem::path& dir, Scope scope) {
    Entry entry;
    entry.type = EntryType::kSkill;
    entry.scope = scope;
    entry.name = dir.filename().string();
    entry.path = dir / "SKILL.md";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(entry.path, ec)) return std::nullopt;
    // As for the dir itself (ForEachEntryIn): a project's skill is a file in
    // the project, never what a link in it points at.
    if (scope == Scope::kProject && std::filesystem::is_symlink(entry.path, ec)) {
        return std::nullopt;
    }
    std::string error;
    const auto parsed = ReadMarkdown(entry.path, error);
    if (!parsed) return std::nullopt;  // the skills plugin reports broken skills
    const auto learned = BoolField(parsed->frontmatter, "learned", error);
    if (!learned || !*learned) return std::nullopt;
    ParseCommon(entry, *parsed);
    DropUnshownBody(entry);
    return entry;
}

template <typename Visit>
void ForEachEntryIn(const std::filesystem::path& dir, Scope scope, Visit visit) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.empty() || name.front() == '.') continue;  // .DS_Store, editor droppings
        // A project's entry is a file in the project: a link in a cloned
        // repository would read, and let the view delete through, whatever
        // it points at.
        std::error_code link_ec;
        if (scope == Scope::kProject && it->is_symlink(link_ec)) continue;
        visit(it->path());
    }
}

// The candidates in `dir` that `keep` accepts, the first kMaxEntriesScanned
// by name (a stable set, so the section stays the same between sessions);
// the rest are added to `not_loaded`. Names only: nothing is read yet.
template <typename Keep>
std::vector<std::filesystem::path> Candidates(const std::filesystem::path& dir, Scope scope,
                                              Keep keep, std::size_t& not_loaded) {
    std::vector<std::filesystem::path> paths;
    ForEachEntryIn(dir, scope, [&](const std::filesystem::path& path) {
        if (keep(path)) paths.push_back(path);
    });
    if (paths.size() > kMaxEntriesScanned) {
        // By the entry's name -- a fact's file stem, a skill's directory --
        // so the set kept is the first the listing shows.
        const auto name_of = [](const std::filesystem::path& path) {
            return path.extension() == ".md" ? path.stem().string() : path.filename().string();
        };
        std::partial_sort(paths.begin(), paths.begin() + kMaxEntriesScanned, paths.end(),
                          [&name_of](const std::filesystem::path& a,
                                     const std::filesystem::path& b) {
                              return name_of(a) < name_of(b);
                          });
        not_loaded += paths.size() - kMaxEntriesScanned;
        paths.resize(kMaxEntriesScanned);
    }
    return paths;
}

bool IsFactFile(const std::filesystem::path& path) {
    std::error_code ec;
    return path.extension() == ".md" && std::filesystem::is_regular_file(path, ec);
}

bool IsSkillDir(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
}

void ScanFacts(const std::filesystem::path& dir, Scope scope, std::vector<Entry>& out,
               std::size_t& not_loaded) {
    for (const auto& path : Candidates(dir, scope, IsFactFile, not_loaded)) {
        out.push_back(LoadFact(path, scope));
    }
}

// A skill directory is a candidate before its SKILL.md says whether it is a
// learned one, so a curated skill past the cap counts as not loaded too.
void ScanSkills(const std::filesystem::path& dir, Scope scope, std::vector<Entry>& out,
                std::size_t& not_loaded) {
    for (const auto& path : Candidates(dir, scope, IsSkillDir, not_loaded)) {
        if (auto entry = LoadLearnedSkill(path, scope)) out.push_back(std::move(*entry));
    }
}

// Total over what can coexist on disk (a global and a project entry may share
// a name): an order with ties left them in whatever order std::sort chose, in
// the Memory section's cached prefix and in every by-name lookup.
bool ByName(const Entry& a, const Entry& b) {
    return std::tie(a.name, a.type, a.scope) < std::tie(b.name, b.type, b.scope);
}

}  // namespace

const char* TypeName(EntryType type) { return type == EntryType::kSkill ? "skill" : "fact"; }
const char* ScopeName(Scope scope) { return scope == Scope::kGlobal ? "global" : "project"; }

std::filesystem::path FactsDir(Scope scope, const Locations& where) {
    return scope == Scope::kGlobal ? where.config_dir / "memory"
                                   : common::ProjectLocalDir(where.project_root) / "memory";
}

std::filesystem::path SkillsDir(Scope scope, const Locations& where) {
    return scope == Scope::kGlobal ? where.config_dir / "skills"
                                   : common::ProjectLocalDir(where.project_root) / "skills";
}

bool InsideProject(const std::filesystem::path& dir, const std::filesystem::path& project_root) {
    std::error_code ec;
    const auto root = std::filesystem::weakly_canonical(project_root, ec);
    if (ec || root.empty()) return false;
    const auto resolved = std::filesystem::weakly_canonical(dir, ec);
    if (ec) return false;
    auto at = resolved.begin();
    for (const auto& part : root) {
        if (at == resolved.end() || *at != part) return false;
        ++at;
    }
    return true;
}

std::vector<std::filesystem::path> ReadRoots(const Locations& where) {
    std::vector<std::filesystem::path> roots{FactsDir(Scope::kGlobal, where),
                                             SkillsDir(Scope::kGlobal, where)};
    if (!where.project_root.empty() && where.project_trusted) {
        // A read root lifts the outside-project ask: one a symlink leads out
        // of the project would open whatever it points at.
        for (auto dir : {FactsDir(Scope::kProject, where), SkillsDir(Scope::kProject, where)}) {
            if (InsideProject(dir, where.project_root)) roots.push_back(std::move(dir));
        }
    }
    return roots;
}

std::vector<Entry> ScanScope(Scope scope, const Locations& where, std::size_t* not_loaded) {
    std::vector<Entry> out;
    if (scope == Scope::kProject && where.project_root.empty()) return out;
    std::size_t unread = 0;
    const auto scan = [&](const std::filesystem::path& dir, auto scan_dir) {
        if (scope == Scope::kGlobal || InsideProject(dir, where.project_root)) {
            scan_dir(dir, scope, out, unread);
        }
    };
    scan(FactsDir(scope, where), ScanFacts);
    scan(SkillsDir(scope, where), ScanSkills);
    std::sort(out.begin(), out.end(), ByName);
    if (not_loaded != nullptr) *not_loaded += unread;
    return out;
}

std::vector<Entry> ScanVisible(const Locations& where, std::size_t* not_loaded) {
    return ScanVisible(where, ScopeRules{}, not_loaded);
}

std::vector<Entry> ScanVisible(const Locations& where, const ScopeRules& rules,
                               std::size_t* not_loaded) {
    // A scope the preset does not read is not scanned at all: its entries
    // are neither shown, counted against the budget, nor counted unread.
    std::vector<Entry> out;
    if (rules.Reads(Scope::kGlobal)) out = ScanScope(Scope::kGlobal, where, not_loaded);
    if (where.project_trusted && rules.Reads(Scope::kProject)) {
        auto project = ScanScope(Scope::kProject, where, not_loaded);
        out.insert(out.end(), std::make_move_iterator(project.begin()),
                   std::make_move_iterator(project.end()));
    }
    std::sort(out.begin(), out.end(), ByName);
    return out;
}

bool FolderFull(EntryType type, Scope scope, const Locations& where) {
    const bool fact = type == EntryType::kFact;
    std::size_t count = 0;
    ForEachEntryIn(fact ? FactsDir(scope, where) : SkillsDir(scope, where), scope,
                   [&](const std::filesystem::path& path) {
                       if (fact ? IsFactFile(path) : IsSkillDir(path)) ++count;
                   });
    return count >= kMaxEntriesScanned;
}

std::size_t CountProjectEntries(const std::filesystem::path& project_root) {
    // Counted by name, never read: the project is not trusted yet, and its
    // files must not reach the frontmatter parser before it is.
    Locations where;
    where.project_root = project_root;
    const auto dir = FactsDir(Scope::kProject, where);
    if (!InsideProject(dir, project_root)) return 0;
    std::size_t count = 0;
    ForEachEntryIn(dir, Scope::kProject, [&](const std::filesystem::path& path) {
        std::error_code ec;
        if (path.extension() == ".md" && std::filesystem::is_regular_file(path, ec)) ++count;
    });
    return count;
}

namespace {

constexpr std::string_view kGlobalMark = " (global)";

// The body as a pinned fact shows it: without its trailing blanks.
std::string_view PinnedBody(const Entry& entry) {
    std::string_view body = entry.body;
    while (!body.empty() && (body.back() == '\n' || body.back() == ' ')) body.remove_suffix(1);
    return body;
}

std::string_view GlobalMark(const Entry& entry) {
    return entry.scope == Scope::kGlobal ? kGlobalMark : std::string_view();
}

}  // namespace

std::string RenderPinned(const Entry& entry) {
    std::string out = "### " + entry.name;
    out += GlobalMark(entry);
    out += "\n";
    out += PinnedBody(entry);
    return out + "\n";
}

std::string RenderLine(const Entry& entry) {
    if (entry.type == EntryType::kSkill) {
        return "- " + entry.name + ": " + entry.description + "\n";  // the skill listing's form
    }
    std::string out = "- " + entry.name;
    out += GlobalMark(entry);
    return out + ": " + entry.description + "\n";
}

// An entry's own lines, not the section's scaffolding (headings, legend):
// the budget counts what entries cost, and bytes/4 is a heuristic anyway.
// Counted, not rendered: a sort by cost asks for it per comparison, and a
// pinned body is up to the read cap.
std::size_t CostBytes(const Entry& entry) {
    if (!entry.error.empty()) return 0;
    if (entry.type == EntryType::kFact && entry.pinned) {
        return std::string_view("### ").size() + entry.name.size() + GlobalMark(entry).size() +
               1 + PinnedBody(entry).size() + 1;
    }
    const std::size_t mark = entry.type == EntryType::kSkill ? 0 : GlobalMark(entry).size();
    return std::string_view("- ").size() + entry.name.size() + mark +
           std::string_view(": ").size() + entry.description.size() + 1;
}

int EstimateTokens(std::size_t bytes) {
    const auto per_token = static_cast<std::size_t>(agent::kEstimatedBytesPerToken);
    return static_cast<int>((bytes + per_token - 1) / per_token);
}

int CostTokens(const Entry& entry) { return EstimateTokens(CostBytes(entry)); }

int TotalTokens(const std::vector<Entry>& entries) {
    int total = 0;
    for (const auto& entry : entries) total += CostTokens(entry);
    return total;
}

std::string FormatEntryFile(const Entry& entry) {
    YAML::Emitter out;
    out << YAML::BeginMap;
    out << YAML::Key << "name" << YAML::Value << entry.name;
    out << YAML::Key << "description" << YAML::Value << entry.description;
    if (entry.type == EntryType::kFact && entry.pinned) {
        out << YAML::Key << "pinned" << YAML::Value << true;
    }
    if (entry.type == EntryType::kSkill) out << YAML::Key << "learned" << YAML::Value << true;
    out << YAML::EndMap;
    std::string body = entry.body;
    if (body.empty() || body.back() != '\n') body += '\n';
    return std::string("---\n") + out.c_str() + "\n---\n" + body;
}

bool WriteEntry(const Entry& entry, std::string& error) {
    std::error_code ec;
    std::filesystem::create_directories(entry.path.parent_path(), ec);
    if (ec) {
        error = "cannot create " + entry.path.parent_path().string() + ": " + ec.message();
        return false;
    }
    const auto outcome = common::write_file(entry.path, FormatEntryFile(entry));
    if (!outcome.ok) {
        error = "cannot write " + entry.path.string() + ": " + outcome.error;
        // A new skill's directory, left empty, would take the name for good:
        // a skill name whose directory exists is refused. Only an empty one
        // goes.
        if (entry.type == EntryType::kSkill) std::filesystem::remove(entry.path.parent_path(), ec);
        return false;
    }
    return true;
}

bool DeleteEntry(const Entry& entry, std::string& error) {
    std::error_code ec;
    if (!std::filesystem::remove(entry.path, ec) && ec) {
        error = "cannot delete " + entry.path.string() + ": " + ec.message();
        return false;
    }
    if (entry.type == EntryType::kSkill) {
        // Only an empty directory: a skill may have gained supporting files
        // that are not memory's to delete.
        std::filesystem::remove(entry.path.parent_path(), ec);
    }
    return true;
}

std::string Preview(const std::string& body) {
    std::string line = OneLine(body);
    if (common::CountCodePoints(line) <= kPreviewChars) return line;
    return common::TruncateCodePoints(line, kPreviewChars) + "...";
}

std::optional<std::string> ReadBody(const Entry& entry) {
    if (entry.body_loaded) return entry.body;
    std::string error;
    auto parsed = ReadMarkdown(entry.path, error);
    if (!parsed) return std::nullopt;
    return std::move(parsed->body);
}

}  // namespace minimal::memory

#include "memory_files.hpp"

#include <algorithm>
#include <optional>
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
namespace {

// Folds newlines and runs of whitespace into single spaces: a description is
// one line wherever it renders.
std::string OneLine(std::string_view text) {
    std::string out;
    bool space = false;
    for (const char c : text) {
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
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
        error = std::string("frontmatter parse error: ") + e.what();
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

// Fills name/description/body; sets entry.error on any problem.
void ParseCommon(Entry& entry, const config::ParsedFrontmatter& parsed) {
    const std::string declared = Field(parsed.frontmatter, "name");
    if (!declared.empty() && declared != entry.name) {
        entry.error = "frontmatter name '" + declared + "' does not match the file name";
        return;
    }
    entry.description = OneLine(Field(parsed.frontmatter, "description"));
    if (entry.description.empty()) {
        entry.error = "missing frontmatter field: description";
        return;
    }
    entry.body = parsed.body;
}

Entry LoadFact(const std::filesystem::path& path, Scope scope) {
    Entry entry;
    entry.type = EntryType::kFact;
    entry.scope = scope;
    entry.name = path.stem().string();
    entry.path = path;
    const auto parsed = ReadMarkdown(path, entry.error);
    if (!parsed) return entry;
    ParseCommon(entry, *parsed);
    if (!entry.error.empty()) return entry;
    if (const auto pinned = BoolField(parsed->frontmatter, "pinned", entry.error)) {
        entry.pinned = *pinned;
    }
    return entry;
}

// nullopt: not a learned skill (a curated one, or not a skill at all) -- not
// memory's to show, count or touch.
std::optional<Entry> LoadLearnedSkill(const std::filesystem::path& dir, Scope scope) {
    Entry entry;
    entry.type = EntryType::kSkill;
    entry.scope = scope;
    entry.name = dir.filename().string();
    entry.path = dir / "SKILL.md";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(entry.path, ec)) return std::nullopt;
    std::string error;
    const auto parsed = ReadMarkdown(entry.path, error);
    if (!parsed) return std::nullopt;  // the skills plugin reports broken skills
    const auto learned = BoolField(parsed->frontmatter, "learned", error);
    if (!learned || !*learned) return std::nullopt;
    ParseCommon(entry, *parsed);
    return entry;
}

template <typename Visit>
void ForEachEntryIn(const std::filesystem::path& dir, Visit visit) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.empty() || name.front() == '.') continue;  // .DS_Store, editor droppings
        visit(it->path());
    }
}

void ScanFacts(const std::filesystem::path& dir, Scope scope, std::vector<Entry>& out) {
    ForEachEntryIn(dir, [&](const std::filesystem::path& path) {
        std::error_code ec;
        if (path.extension() == ".md" && std::filesystem::is_regular_file(path, ec)) {
            out.push_back(LoadFact(path, scope));
        }
    });
}

void ScanSkills(const std::filesystem::path& dir, Scope scope, std::vector<Entry>& out) {
    ForEachEntryIn(dir, [&](const std::filesystem::path& path) {
        std::error_code ec;
        if (!std::filesystem::is_directory(path, ec)) return;
        if (auto entry = LoadLearnedSkill(path, scope)) out.push_back(std::move(*entry));
    });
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

std::vector<std::filesystem::path> ReadRoots(const Locations& where) {
    std::vector<std::filesystem::path> roots{FactsDir(Scope::kGlobal, where),
                                             SkillsDir(Scope::kGlobal, where)};
    if (!where.project_root.empty() && where.project_trusted) {
        roots.push_back(FactsDir(Scope::kProject, where));
        roots.push_back(SkillsDir(Scope::kProject, where));
    }
    return roots;
}

std::vector<Entry> ScanScope(Scope scope, const Locations& where) {
    std::vector<Entry> out;
    if (scope == Scope::kProject && where.project_root.empty()) return out;
    ScanFacts(FactsDir(scope, where), scope, out);
    ScanSkills(SkillsDir(scope, where), scope, out);
    std::sort(out.begin(), out.end(), ByName);
    return out;
}

std::vector<Entry> ScanVisible(const Locations& where) {
    std::vector<Entry> out = ScanScope(Scope::kGlobal, where);
    if (where.project_trusted) {
        auto project = ScanScope(Scope::kProject, where);
        out.insert(out.end(), std::make_move_iterator(project.begin()),
                   std::make_move_iterator(project.end()));
    }
    std::sort(out.begin(), out.end(), ByName);
    return out;
}

std::size_t CountProjectEntries(const std::filesystem::path& project_root) {
    Locations where;
    where.project_root = project_root;
    return ScanScope(Scope::kProject, where).size();
}

std::string RenderPinned(const Entry& entry) {
    std::string body = entry.body;
    while (!body.empty() && (body.back() == '\n' || body.back() == ' ')) body.pop_back();
    return "### " + entry.name + (entry.scope == Scope::kGlobal ? " (global)" : "") + "\n" +
           body + "\n";
}

std::string RenderLine(const Entry& entry) {
    if (entry.type == EntryType::kSkill) {
        return "- " + entry.name + ": " + entry.description + "\n";  // the skill listing's form
    }
    return "- " + entry.name + (entry.scope == Scope::kGlobal ? " (global)" : "") + ": " +
           entry.description + "\n";
}

std::size_t CostBytes(const Entry& entry) {
    if (!entry.error.empty()) return 0;
    return entry.type == EntryType::kFact && entry.pinned ? RenderPinned(entry).size()
                                                         : RenderLine(entry).size();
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

}  // namespace minimal::memory

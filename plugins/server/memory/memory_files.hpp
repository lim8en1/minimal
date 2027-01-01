#pragma once

// Memory entries are markdown files -- readable, editable by hand, and for
// project scope committed with the project:
//
//   fact           <worktree>/.minimal/memory/<name>.md     <config>/memory/<name>.md
//   learned skill  <worktree>/.minimal/skills/<name>/SKILL.md  <config>/skills/<name>/SKILL.md
//
// A fact's frontmatter holds name, description and (when set) pinned: true. A
// learned skill is an ordinary SKILL.md whose frontmatter says learned: true;
// the skills plugin loads it like any other skill, and deleting that line
// hands the skill over to the operator (it leaves the memory budget). Memory
// manages learned skills only in the two directories it writes to.
//
// Every entry has a cost: the bytes it puts into every session's context.
// The rendering and the cost come from the same functions below, so the
// budget always measures what is actually shown.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace minimal::memory {

enum class EntryType { kFact, kSkill };
enum class Scope { kProject, kGlobal };

const char* TypeName(EntryType type);   // "fact" | "skill"
const char* ScopeName(Scope scope);     // "project" | "global"

struct Entry {
    EntryType type = EntryType::kFact;
    Scope scope = Scope::kProject;
    std::string name;
    std::string description;
    // Kept by a scan only where the section shows it (a pinned fact's):
    // another entry's is read when asked for (ReadBody), and `preview` is
    // its first line.
    std::string body;
    bool body_loaded = true;
    std::string preview;
    bool pinned = false;  // facts only
    std::filesystem::path path;  // the fact's .md, or the skill's SKILL.md
    // Non-empty: the file could not be read or parsed. Such an entry is not
    // shown to the model and costs nothing; the memory view lists it so the
    // operator can fix or delete it.
    std::string error;
};

// Where the entries a session sees live.
struct Locations {
    std::filesystem::path project_root;  // the worktree root; empty = no project
    // False: the project's entries are neither shown nor written (a cloned
    // repository's pinned "facts" would otherwise be standing instructions).
    bool project_trusted = false;
    std::filesystem::path config_dir;
};

// What one session's preset may do with a scope (memory_scopes.hpp parses
// it from the preset): kOff hides its entries, kRead shows them without
// saves or deletes. The default is every scope read_write; the operator's
// /memory view is not a session and always sees both.
enum class ScopeAccess { kOff, kRead, kReadWrite };
struct ScopeRules {
    ScopeAccess global = ScopeAccess::kReadWrite;
    ScopeAccess project = ScopeAccess::kReadWrite;

    ScopeAccess Of(Scope scope) const { return scope == Scope::kGlobal ? global : project; }
    bool Reads(Scope scope) const { return Of(scope) != ScopeAccess::kOff; }
    bool Writes(Scope scope) const { return Of(scope) == ScopeAccess::kReadWrite; }
    bool ReadsAny() const { return Reads(Scope::kGlobal) || Reads(Scope::kProject); }
    bool WritesAny() const { return Writes(Scope::kGlobal) || Writes(Scope::kProject); }
};

std::filesystem::path FactsDir(Scope scope, const Locations& where);
std::filesystem::path SkillsDir(Scope scope, const Locations& where);

// Whether `dir` resolves (symlinks followed) to `project_root` or below it.
// A project's memory directories count only when they do: a symlink in a
// cloned repository must not turn another directory into the project's
// memory, to read, write or delete in.
bool InsideProject(const std::filesystem::path& dir, const std::filesystem::path& project_root);

// The directories a session's entries are read from: the global facts and
// skills directories, and the project's only when it is trusted and they are
// inside it. Read
// roots (ToolRegistry::AddReadRoots): the model may open an entry's file by
// path wherever the project is. <config>/skills is the skills plugin's root
// too; the overlap is fine, core counts it once.
std::vector<std::filesystem::path> ReadRoots(const Locations& where);

// One scope's facts and learned skills, sorted by name. Never throws. Each
// directory is read up to kMaxEntriesScanned candidates (the first by name);
// the ones past it are added to `not_loaded` when given.
std::vector<Entry> ScanScope(Scope scope, const Locations& where,
                             std::size_t* not_loaded = nullptr);
// What a session sees: global entries, plus the project's when it is trusted
// -- of the scopes `rules` reads (the default: both).
std::vector<Entry> ScanVisible(const Locations& where, std::size_t* not_loaded = nullptr);
std::vector<Entry> ScanVisible(const Locations& where, const ScopeRules& rules,
                               std::size_t* not_loaded = nullptr);
// Whether the folder an entry of `type` in `scope` is saved to already holds
// as many candidates as a scan reads (kMaxEntriesScanned): a new entry there
// would be written and never loaded, or push a loaded one out.
bool FolderFull(EntryType type, Scope scope, const Locations& where);
// The project's saved facts whatever its trust, counted by file name and
// never read (an untrusted project's files are not parsed): the trust
// prompt's inventory and the "not loaded" notice. Learned skills are the
// skills plugin's to count.
std::size_t CountProjectEntries(const std::filesystem::path& project_root);

// The Memory section's renderings, and the cost each puts into context. A
// learned skill's cost is its line in the skill tool's listing.
std::string RenderPinned(const Entry& entry);
std::string RenderLine(const Entry& entry);
std::size_t CostBytes(const Entry& entry);
int EstimateTokens(std::size_t bytes);
int CostTokens(const Entry& entry);
int TotalTokens(const std::vector<Entry>& entries);

// The file an entry is stored as (frontmatter + body).
std::string FormatEntryFile(const Entry& entry);
// Creates the directory and writes the file atomically. False + error on
// failure, the original left untouched.
bool WriteEntry(const Entry& entry, std::string& error);
// Removes a fact's file, or a learned skill's SKILL.md and then its
// directory when nothing else is left in it.
bool DeleteEntry(const Entry& entry, std::string& error);

// The first kPreviewChars of the body on one line.
std::string Preview(const std::string& body);

// An entry's body: the one held, or its file's read again where a scan did
// not keep it. nullopt when the file no longer reads.
std::optional<std::string> ReadBody(const Entry& entry);

}  // namespace minimal::memory

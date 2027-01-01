#pragma once

// Per-preset skill access: what the operator's slice (plugins.d/skills.json
// "permissions") and a preset's `skills` entry's permissions say about each
// skill, over the defaults in permission.hpp.
//
//   {"*": "allow", "@learned": "allow", "style": "preload", "secret": "deny"}
//
// A list (["a", "b"]) is shorthand for every entry = allow. Absent = deny.
// A skill's mode is its own entry, else `@learned` when it is a learned skill
// (frontmatter `learned: true`, written by the memory plugin), else `*`. The
// class selector is what lets a learned skill pass at all: a preset cannot name
// a skill that did not exist when it was written.

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/context_section.hpp"
#include "skill_registry.hpp"

namespace minimal::skills {

// Ordered widest to narrowest: Preload (the body ships in the system prompt,
// always on), then Allow, Ask, Deny.
enum class SkillMode {
    Preload = 0,  // body appended to the system prompt; not callable via the tool
    Allow = 1,    // listed; the `skill` tool loads it outright
    Ask = 2,      // listed; loading prompts (grant key `skill:<name>`)
    Deny = 3,     // absent from the listing; the `skill` tool is refused
};

using SkillAccess = std::map<std::string, SkillMode>;

// Parses one slice (null -> empty). Throws std::runtime_error naming `where`.
SkillAccess ParseSkillAccess(const nlohmann::json& slice, const std::string& where);

// The selector covering every learned skill. '@' cannot start a skill name the
// memory plugin writes (kebab-case), so it cannot shadow a real skill.
inline constexpr const char* kLearnedSelector = "@learned";

// The mode one skill gets: its own entry, else kLearnedSelector for a learned
// skill, else "*", else Deny.
SkillMode ModeFor(const SkillAccess& access, const std::string& name, bool learned);

// `access` against the root's loaded skills: "*" and "@learned" expanded, unknown and
// not-loaded names dropped, Deny entries dropped (absence IS deny). Sorted,
// so every rendering of it is deterministic (it sits in the cached prefix).
SkillAccess ResolveForRoot(const SkillAccess& access, const std::vector<SkillMeta>& merged);

// One skill's mode clamped to another's -- an untrusted preset's entry to
// the operator's: the stricter of the two, Deny on either side denies, and a
// preload on either side stays a preload only against allow or preload
// (against ask it is Deny: preloading would skip that side's prompt). For an
// untrusted preset, skills_model.cpp's Narrowed first turns the preset's
// preload into allow unless the operator preloads that name too.
SkillMode ClampMode(SkillMode mode, SkillMode ceiling);

// "Available skills:\n- name: description" for the Allow/Ask entries (no
// trailing newline -- it is appended to the tool description), "" if none.
std::string RenderListing(const SkillAccess& resolved, const std::vector<SkillMeta>& merged);

// One section per preloaded skill -- its body, sourced from its SKILL.md
// (relative to the project root when it is the project's own) -- for core to
// frame; none if no skill is preloaded. `merged` is the skills `resolved`
// was resolved against: each body is read from the declaration there, not
// looked up again by name. A preload whose body cannot be read is skipped
// with a warning (it is neither in the prompt nor callable -- the gate
// denies preload entries).
std::vector<llm::ContextSection> RenderPreloads(const SkillAccess& resolved,
                                                const std::vector<SkillMeta>& merged,
                                                const std::filesystem::path& project_root);

}  // namespace minimal::skills

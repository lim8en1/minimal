#pragma once

// Per-preset skill access: what the operator's slice (plugins.d/skills.json
// "permissions") and a preset's `plugins: - skills:` entry say about each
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

// The ORDERING is the subagent clamp lattice: Preload is the WIDEST mode (the
// body ships in the system prompt, always on) and Deny the narrowest, so
// clamping a child takes the elementwise MAX -- a child can never widen into
// a preload its parent lacks, and a parent's deny beats every child request.
// The exception (ClampToParent): a preload is never tool-loadable, so a
// preload on either side with allow on the other clamps to preload, and with
// ask to deny -- a listing entry no gate would let load is never produced.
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

// Elementwise most-restrictive against the parent's resolved map; a skill the
// parent lacks is deny; a preload against allow stays a preload, against ask
// it is deny (see SkillMode).
SkillAccess ClampToParent(const SkillAccess& child, const SkillAccess& parent);

// "Available skills:\n- name: description" for the Allow/Ask entries (no
// trailing newline -- it is appended to the tool description), "" if none.
std::string RenderListing(const SkillAccess& resolved, const std::vector<SkillMeta>& merged);

// One section per preloaded skill -- its body, sourced from its SKILL.md
// (relative to the project root when it is the project's own) -- for core to
// frame; none if no skill is preloaded. A preload whose body cannot be read
// is skipped with a warning (it is neither in the prompt nor callable -- the
// gate denies preload entries).
std::vector<llm::ContextSection> RenderPreloads(const SkillAccess& resolved,
                                                const SkillRegistry& registry,
                                                const std::filesystem::path& project_root);

}  // namespace minimal::skills

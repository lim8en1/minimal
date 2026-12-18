#pragma once

// The permissions of the `skill` tool: which skills a session may load. The
// slice (skill_access.hpp) maps a skill's name -- or "*", or "@learned" for
// every learned skill -- to allow, ask, deny or preload, and is set by an
// operator (plugins.d/skills.json "permissions") or a preset (`plugins:
// - skills: [...]`). A name's entry replaces the lower layer's entry for it.

#include "skill_access.hpp"

namespace minimal::skills {

// Before any slice speaks: learned skills (written by the memory plugin) are
// the agent's own notes, so it may load them; every other skill is denied
// until a slice names it.
inline SkillAccess DefaultSkillAccess() { return {{std::string(kLearnedSelector), SkillMode::Allow}}; }

}  // namespace minimal::skills

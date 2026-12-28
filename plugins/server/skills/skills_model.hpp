#pragma once

// The skills plugin's permission model: it governs the `skill` tool, per skill
// name. Slices (opaque to core):
//   plugins.d/skills.json  "permissions"         {"<skill>|*|@learned": allow|ask|deny|preload}
//   preset frontmatter     plugins: - skills: ... (same shape, or a list = allow)
// over the defaults in permission.hpp. The preset's entry for a name replaces
// the operator's, which replaces the default's -- except that a project-local
// (untrusted) preset's entry is clamped to the operator's first: it may only
// narrow, and its preload counts as an allow. A preload entry is
// not callable (its body is in the system prompt), so it resolves to deny,
// like an absent one.

#include <memory>

#include "minimal/tools/permission_model.hpp"
#include "skill_access.hpp"

namespace minimal::skills {

// The layer BuildLayer produces and every consumer of a bound "skills" model
// reads back (the definition builder and the preload appendix included).
struct SkillsLayer {
    SkillAccess access;  // merged global + preset, "*" not yet expanded
};

// `registry` (borrowed, may be null) lets the startup lint name entries that
// match no global skill; project skills are unknown until a session's root.
std::shared_ptr<const tools::PermissionModel> MakeSkillsPermissionModel(
    const SkillRegistry* registry = nullptr);

// The bound "skills" layer in a preset's models, or null.
const SkillsLayer* FindSkillsLayer(const tools::PermissionModels& models);

}  // namespace minimal::skills

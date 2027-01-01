#pragma once

// The skills plugin's preset-resolution extensions (registered through
// minimal_plugin_register_preset_extensions): what each resolved preset gets.

#include <filesystem>
#include <optional>
#include <string_view>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "skill_access.hpp"
#include "skill_registry.hpp"

namespace minimal::skills {

// The preset's skills for its project root: its bound "skills" layer resolved
// against the loaded skills -- a child session's are its own preset's. A
// learned skill the writer says the preset does not see (its memory scope is
// off there: minimal/ext/skills/learned_visibility.hpp, Found in `services`
// when given) is left out.
SkillAccess ResolvedFor(const agent::PresetToolContext& ctx, const SkillRegistry& registry,
                        const plugins::ServiceRegistry* services = nullptr);

// The skill `name` for `project_root` as a session on a preset whose plugin
// states are `states` (null: none) sees it: FindFor, except that a learned
// skill the writer says the preset does not see is no skill at all -- the
// gate and the tool answer for it as for a name nothing has, its load error
// unsaid (one that failed to load where learned skills are written is judged
// as a learned one: SkillMeta::learned_root). The writer is
// Found in `services` per call (null, or not provided: every skill is seen).
std::optional<SkillMeta> FindSeen(const SkillRegistry& registry,
                                  const plugins::ServiceRegistry* services,
                                  const std::filesystem::path& project_root, std::string_view name,
                                  const config::PresetStates* states);

// The `skill` tool's per-preset definition: the base schema plus the preset's
// listing, or an EMPTY-named definition (tool withheld) when nothing is
// listed and a skill saved during the session would not load either -- nor
// be seen, when the writer says the preset sees no learned skill at all.
agent::PresetToolDefinitionBuilder MakeSkillDefinitionBuilder(
    const SkillRegistry& registry, const plugins::ServiceRegistry* services = nullptr);

// The preloaded skill bodies appended to the preset's system prompt.
agent::PresetPromptAppendix MakePreloadAppendix(
    const SkillRegistry& registry, const plugins::ServiceRegistry* services = nullptr);

}  // namespace minimal::skills

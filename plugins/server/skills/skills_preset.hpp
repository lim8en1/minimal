#pragma once

// The skills plugin's preset-resolution extensions (registered through
// minimal_plugin_register_preset_extensions): what each resolved preset gets.

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/ext/skills/skill_names.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "skill_access.hpp"
#include "skill_registry.hpp"

namespace minimal::skills {

// The skills a session on a preset whose plugin states are `states` sees
// for `project_root`: AllFor, except that a declaration the writer says the
// preset does not see (a learned skill, or one that failed to load where
// learned skills are written -- SkillMeta::learned_root -- in a memory scope
// off there: minimal/ext/skills/learned_visibility.hpp, Found in `services`)
// is as if it were not there -- the next declaration of that name stands in
// (DeclarationsFor), or the name is gone. What the listing and preloads are
// resolved against.
std::vector<SkillMeta> SeenFor(const SkillRegistry& registry,
                               const plugins::ServiceRegistry* services,
                               const std::filesystem::path& project_root,
                               const config::PresetStates& states);

// The skill `name` for `project_root` as a session on a preset whose plugin
// states are `states` (null: none) sees it, as SeenFor does: the nearest
// declaration the writer does not hide. When every one is hidden it is no
// skill at all -- the gate and the tool answer for it as for a name nothing
// has, its load error unsaid. The writer is Found in `services` per call
// (null, or not provided: every skill is seen, and this is FindFor).
std::optional<SkillMeta> FindSeen(const SkillRegistry& registry,
                                  const plugins::ServiceRegistry* services,
                                  const std::filesystem::path& project_root, std::string_view name,
                                  const config::PresetStates* states);

// The "skills.names" service memory asks (minimal/ext/skills/skill_names.hpp):
// FindSeen's declaration, as its path.
class SeenSkillNames final : public SkillNames {
public:
    SeenSkillNames(const SkillRegistry& registry, const plugins::ServiceRegistry* services)
        : registry_(registry), services_(services) {}
    std::optional<std::filesystem::path> Find(
        const std::filesystem::path& project_root, std::string_view name,
        const config::PresetStates* preset_states) const override {
        const auto meta = FindSeen(registry_, services_, project_root, name, preset_states);
        if (!meta) return std::nullopt;
        return meta->body_path;
    }

private:
    const SkillRegistry& registry_;
    const plugins::ServiceRegistry* services_;
};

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

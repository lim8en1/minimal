#pragma once

#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool.hpp"
#include "skill_access.hpp"
#include "skill_registry.hpp"

namespace minimal::skills {

inline constexpr const char* kSkillToolName = "skill";

// The tool's base definition, shared by the SkillTool constructor and the
// per-preset definition builder (skills_preset.cpp), which appends the
// preset's own skill listing -- so the schema lives in exactly one place.
// `saved_skills` is how a skill saved after the preset resolved would load
// (Allow, Ask, or Deny for neither): the `name` parameter offers such names
// only when the gate would let one through.
llm::ToolDefinition MakeSkillToolDefinition(SkillMode saved_skills = SkillMode::Deny);

// The lazy-load trigger: returns a skill's SKILL.md body on invocation. A
// skill's resident cost is its frontmatter, rendered into the tool's
// per-preset description.
//
// The per-skill gate is NOT here: the skills permission model (skills_model)
// governs this tool, so allow/ask/deny/preload and the operator's kill
// switches are all resolved by core's gate before execute
// runs. Disclose offers the stable per-skill grant key ("skill:<name>") so an
// operator's "always" covers later loads of the SAME skill and no other.
class SkillTool : public tools::Tool {
public:
    // `services` finds the learned-skill writer's visibility
    // (learned_visibility.hpp): a learned skill the session's preset does not
    // see is refused as a name no skill has. Null: every skill is seen.
    explicit SkillTool(const SkillRegistry& registry,
                       const plugins::ServiceRegistry* services = nullptr);

    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override;
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override;

private:
    const SkillRegistry& registry_;
    const plugins::ServiceRegistry* services_;
    tools::ToolSpec spec_;
};

}  // namespace minimal::skills

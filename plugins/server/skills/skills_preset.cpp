#include "skills_preset.hpp"

#include <algorithm>
#include <string>

#include "skill_tool.hpp"
#include "skills_model.hpp"

#include "minimal/agent/agent_preset.hpp"

namespace minimal::skills {

SkillAccess ResolvedFor(const agent::PresetToolContext& ctx, const SkillRegistry& registry) {
    const auto merged = registry.AllFor(ctx.project_root);
    const auto* layer = FindSkillsLayer(ctx.preset.permission_models);
    SkillAccess resolved = ResolveForRoot(layer != nullptr ? layer->access : SkillAccess{}, merged);
    if (ctx.parent != nullptr) {
        const auto* parent_layer = FindSkillsLayer(ctx.parent->permission_models);
        resolved = ClampToParent(
            resolved,
            ResolveForRoot(parent_layer != nullptr ? parent_layer->access : SkillAccess{}, merged));
    }
    return resolved;
}

namespace {

// How a skill saved after this preset resolved would load. No entry can name
// it yet, so ModeFor falls through to `@learned`, then `*` -- the lookup the
// gate makes once the skill exists (an empty name matches no entry:
// ParseSkillAccess refuses one). A subagent's load passes its parent's gate
// too, and a preload on either side refuses the load ("already in your
// context"). Allow or Ask when the load would pass, else Deny.
SkillMode SavedSkillMode(const agent::PresetToolContext& ctx) {
    const auto mode_in = [](const tools::PermissionModels& models) {
        const auto* layer = FindSkillsLayer(models);
        return layer != nullptr ? ModeFor(layer->access, std::string(), /*learned=*/true)
                                : SkillMode::Deny;
    };
    const auto loads = [](SkillMode mode) {
        return mode == SkillMode::Allow || mode == SkillMode::Ask;
    };
    const SkillMode own = mode_in(ctx.preset.permission_models);
    if (!loads(own)) return SkillMode::Deny;
    if (ctx.parent == nullptr) return own;
    const SkillMode parent = mode_in(ctx.parent->permission_models);
    return loads(parent) ? std::max(own, parent) : SkillMode::Deny;
}

}  // namespace

agent::PresetToolDefinitionBuilder MakeSkillDefinitionBuilder(const SkillRegistry& registry) {
    return [&registry](const agent::PresetToolContext& ctx) {
        std::string listing =
            RenderListing(ResolvedFor(ctx, registry), registry.AllFor(ctx.project_root));
        llm::ToolDefinition def;
        if (listing.empty()) return def;  // nothing loadable: withhold the tool
        def = MakeSkillToolDefinition(SavedSkillMode(ctx));
        def.description += "\n\n" + std::move(listing);
        return def;
    };
}

agent::PresetPromptAppendix MakePreloadAppendix(const SkillRegistry& registry) {
    return [&registry](const agent::PresetToolContext& ctx) {
        return RenderPreloads(ResolvedFor(ctx, registry), registry, ctx.project_root);
    };
}

}  // namespace minimal::skills

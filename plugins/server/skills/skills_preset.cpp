#include "skills_preset.hpp"

#include <string>
#include <utility>
#include <vector>

#include "skill_tool.hpp"
#include "skills_model.hpp"

#include "minimal/agent/agent_preset.hpp"
#include "minimal/ext/skills/learned_visibility.hpp"

namespace minimal::skills {

namespace {

// Found per use: the writer may Provide it after this plugin loads.
const LearnedVisibility* VisibilityIn(const plugins::ServiceRegistry* services) {
    return services != nullptr
               ? static_cast<const LearnedVisibility*>(services->Find(kLearnedVisibilityServiceName))
               : nullptr;
}

// Whether the writer hides `meta` from a preset whose plugin states are
// `states`: a learned skill, or one that failed to load where learned skills
// are written -- its frontmatter cannot say it is not one -- in a scope the
// preset does not read. Asked before anything about the skill is reported,
// its load error included.
bool Hidden(const LearnedVisibility& visibility, const config::PresetStates& states,
            const SkillMeta& meta) {
    const bool maybe_learned = meta.learned || (!meta.loaded && meta.learned_root);
    return maybe_learned && !visibility.Sees(states, meta.body_path);
}

}  // namespace

std::vector<SkillMeta> SeenFor(const SkillRegistry& registry,
                               const plugins::ServiceRegistry* services,
                               const std::filesystem::path& project_root,
                               const config::PresetStates& states) {
    auto merged = registry.AllFor(project_root);
    const auto* visibility = VisibilityIn(services);
    if (visibility == nullptr) return merged;
    std::vector<SkillMeta> seen;
    seen.reserve(merged.size());
    for (auto& meta : merged) {
        if (!Hidden(*visibility, states, meta)) {
            seen.push_back(std::move(meta));
            continue;
        }
        // Rare (a name declared in two places, the nearer one hidden): the
        // declarations again, past every hidden one.
        for (auto& next : registry.DeclarationsFor(project_root, meta.name)) {
            if (!Hidden(*visibility, states, next)) {
                seen.push_back(std::move(next));
                break;
            }
        }
    }
    return seen;
}

std::optional<SkillMeta> FindSeen(const SkillRegistry& registry,
                                  const plugins::ServiceRegistry* services,
                                  const std::filesystem::path& project_root, std::string_view name,
                                  const config::PresetStates* states) {
    const auto* visibility = VisibilityIn(services);
    if (visibility == nullptr) return registry.FindFor(project_root, name);
    static const config::PresetStates kNone;
    for (auto& meta : registry.DeclarationsFor(project_root, name)) {
        if (!Hidden(*visibility, states != nullptr ? *states : kNone, meta)) return std::move(meta);
    }
    return std::nullopt;
}

namespace {

// How a skill saved after this preset resolved would load. No entry can name
// it yet, so ModeFor falls through to `@learned`, then `*` -- the lookup the
// gate makes once the skill exists (an empty name matches no entry:
// ParseSkillAccess refuses one). A preload refuses the load ("already in your
// context"). Allow or Ask when the load would pass, else Deny -- and Deny
// when the writer says the preset sees no learned skill at all (every scope
// of its memory off): none saved, here or elsewhere, would be the session's.
SkillMode SavedSkillMode(const agent::PresetToolContext& ctx,
                         const plugins::ServiceRegistry* services) {
    if (const auto* visibility = VisibilityIn(services);
        visibility != nullptr && !visibility->SeesAny(ctx.preset.plugin_states)) {
        return SkillMode::Deny;
    }
    const auto mode_in = [](const tools::PermissionModels& models) {
        const auto* layer = FindSkillsLayer(models);
        return layer != nullptr ? layer->ModeOf(std::string(), /*learned=*/true)
                                : SkillMode::Deny;
    };
    const auto loads = [](SkillMode mode) {
        return mode == SkillMode::Allow || mode == SkillMode::Ask;
    };
    const SkillMode own = mode_in(ctx.preset.permission_models);
    return loads(own) ? own : SkillMode::Deny;
}

}  // namespace

agent::PresetToolDefinitionBuilder MakeSkillDefinitionBuilder(
    const SkillRegistry& registry, const plugins::ServiceRegistry* services) {
    return [&registry, services](const agent::PresetToolContext& ctx) {
        const auto seen = SeenFor(registry, services, ctx.project_root, ctx.preset.plugin_states);
        std::string listing =
            RenderListing(ResolveLayerForRoot(FindSkillsLayer(ctx.preset.permission_models), seen),
                          seen);
        const SkillMode saved = SavedSkillMode(ctx, services);
        llm::ToolDefinition def;
        // Nothing listed and nothing a session could save would load: withhold
        // the tool. With learned skills allowed it stays, listing or not -- a
        // session that starts with none may save one, and needs the tool to
        // load it.
        if (listing.empty() && saved == SkillMode::Deny) return def;
        def = MakeSkillToolDefinition(saved);
        if (listing.empty()) listing = "No skill is listed yet.";
        def.description += "\n\n" + std::move(listing);
        return def;
    };
}

agent::PresetPromptAppendix MakePreloadAppendix(const SkillRegistry& registry,
                                                const plugins::ServiceRegistry* services) {
    return [&registry, services](const agent::PresetToolContext& ctx) {
        const auto seen = SeenFor(registry, services, ctx.project_root, ctx.preset.plugin_states);
        return RenderPreloads(
            ResolveLayerForRoot(FindSkillsLayer(ctx.preset.permission_models), seen), seen,
            ctx.project_root);
    };
}

}  // namespace minimal::skills

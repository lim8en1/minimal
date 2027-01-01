// skills -- SKILL.md instruction bundles, loaded on demand or preloaded.
//
//   register_tools              the `skill` tool (loads a skill's body), and
//                               the skill directories as read roots
//   register_permission_models  the per-skill gate on that tool (skills_model)
//                               -- both ask memory's learned_visibility.hpp
//                               whether the preset sees a learned skill
//   register_preset_extensions  per preset: the tool's description lists the
//                               skills that preset may load (or the tool is
//                               withheld when it may load none, listed or
//                               saved during a session), and preloaded
//                               bodies join its system prompt
//   describe_project_content    a project's .minimal/skills/ (and .claude/.agents
//                               overlays) for the trust prompt
//   register_services           "skills.names" (minimal/ext/skills/skill_names.hpp):
//                               whether a name is already a skill, for memory
//   register_reloadables        "skills": what /reload says of skills that
//                               do not load
//
// Skills live in <config dir>/skills/<name>/SKILL.md, plus a trusted project's
// own .minimal/skills/, .claude/skills/ and .agents/skills/. Which skills a preset gets
// is its `skills` entry's permissions over plugins.d/skills.json's
// "permissions" and the defaults (permission.hpp, skills_model.hpp). Disabled, no skill tool exists and
// nothing about skills reaches a prompt.

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "minimal/ext/skills/skill_names.hpp"
#include "skill_registry.hpp"
#include "skill_tool.hpp"
#include "skills_model.hpp"
#include "skills_preset.hpp"

namespace {

using minimal::skills::SkillRegistry;

// Process lifetime, like the plugin itself (never unloaded): every object
// registered below holds a reference into it.
std::unique_ptr<SkillRegistry>& Registry() {
    static std::unique_ptr<SkillRegistry> registry;
    return registry;
}

// Stands in for a host that provides no core.project_trust: a project's
// own skills are its content, and without the trust gate none of them load
// (failing open would load an untrusted repository's skills unasked).
class NoProjectTrust final : public minimal::config::ProjectTrustQuery {
public:
    bool Allows(const std::filesystem::path&) const override { return false; }
};

SkillRegistry& EnsureRegistry(const minimal::plugins::PluginRegistrationContext& context) {
    auto& registry = Registry();
    if (!registry) {
        registry = std::make_unique<SkillRegistry>(
            SkillRegistry::Load(minimal::common::ConfigDir()));
        void* trust = context.services != nullptr
                          ? context.services->Find(minimal::config::kProjectTrustServiceName)
                          : nullptr;
        if (trust != nullptr) {
            registry->SetProjectTrust(static_cast<minimal::config::ProjectTrustQuery*>(trust));
        } else {
            static const NoProjectTrust kNoTrust;
            registry->SetProjectTrust(&kNoTrust);
            minimal::common::DefaultLogger().warn(
                "skills: the host provides no project trust service; project skills are not "
                "loaded");
        }
        // Load() logged its own diagnostics: asking scan_error()/All() here
        // re-stat'ed every skill stamp once per call, four passes at startup.
    }
    return *registry;
}

// The registry's FindFor as the preset sees it (FindSeen), as the
// cross-plugin contract asks it.
class RegistrySkillNames final : public minimal::skills::SkillNames {
public:
    RegistrySkillNames(const SkillRegistry& registry,
                       const minimal::plugins::ServiceRegistry* services)
        : registry_(registry), services_(services) {}
    std::optional<std::filesystem::path> Find(
        const std::filesystem::path& project_root, std::string_view name,
        const minimal::config::PresetStates* preset_states) const override {
        const auto meta =
            minimal::skills::FindSeen(registry_, services_, project_root, name, preset_states);
        if (!meta) return std::nullopt;
        return meta->body_path;
    }

private:
    const SkillRegistry& registry_;
    const minimal::plugins::ServiceRegistry* services_;
};

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("skills")

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    SkillRegistry& skills = EnsureRegistry(context);
    registry.Register(std::make_unique<minimal::skills::SkillTool>(skills, context.services));
    // A loaded skill names its directory so its sibling files are read by
    // path: reading where skills load from is not reaching outside the
    // project. Only the directories this registry itself reads.
    registry.AddReadRoots([&skills](const std::filesystem::path& project_root) {
        return skills.ReadRootsFor(project_root);
    });
}

void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register(
        minimal::skills::MakeSkillsPermissionModel(&EnsureRegistry(context), context.services));
}

void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& extensions,
    const minimal::plugins::PluginRegistrationContext& context) {
    const SkillRegistry& registry = EnsureRegistry(context);
    // The services, for the learned-skill writer's say on what a preset
    // sees (learned_visibility.hpp), Found per resolve.
    extensions.AddDefinitionBuilder(
        minimal::skills::kSkillToolName,
        minimal::skills::MakeSkillDefinitionBuilder(registry, context.services));
    extensions.AddPromptAppendix(
        minimal::skills::MakePreloadAppendix(registry, context.services));
}

// The index re-stats its files on every lookup, so a new session lists an
// edited or added skill already; /reload asks it for the one thing an edit
// can leave unexplained -- a skill that no longer loads, and why.
void minimal_plugin_register_reloadables(
    minimal::agent::ReloadRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    const SkillRegistry& skills = EnsureRegistry(context);
    registry.Register("skills", [&skills](const minimal::agent::ReloadScope& scope) {
        minimal::agent::ReloadReport report;
        report.problems = minimal::skills::SkillProblems(skills, scope.project_root);
        return report;
    });
}

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    // Process lifetime, like the registry it reads.
    static RegistrySkillNames names(EnsureRegistry(context), context.services);
    services.Provide(std::string(minimal::skills::kSkillNamesServiceName),
                     static_cast<minimal::skills::SkillNames*>(&names));
}

void minimal_plugin_describe_project_content(
    const std::filesystem::path& project_root,
    std::vector<minimal::config::ProjectContentCount>& out) {
    const std::size_t count = minimal::skills::CountProjectSkills(project_root);
    out.push_back({"skill", "skills", count});
}

}  // extern "C"

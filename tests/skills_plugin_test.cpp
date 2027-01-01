// The skills plugin's preset seams, end to end through AgentPresetRegistry:
// its permission model bound to the slice on each preset's `plugins:
// skills:` entry, the per-preset `skill` tool definition, and preloaded bodies in the
// system prompt -- the same for a child session as for any other.

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/common/plugin_config.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/permission_model.hpp"
#include "skill_registry.hpp"
#include "skill_tool.hpp"
#include "skills_model.hpp"
#include "skills_preset.hpp"

using namespace minimal;
using agent::AgentPresetRegistry;

namespace {

struct SkillsHarness {
    testing::TempDir tempdir;
    std::filesystem::path dir = tempdir.path();
    tools::PermissionModelRegistry models;
    agent::PresetExtensionRegistry extensions;
    std::unique_ptr<skills::SkillRegistry> skills;
    std::unique_ptr<AgentPresetRegistry> registry;

    SkillsHarness() {
        Write("providers.json",
              R"({"providers":{"p":{"backend":"openai","url":"http://x/v1","models":{"m":{}}}}})");
        Write("settings.json", R"({"default_agent_preset":"build","default_model":"p/m"})");
        Write("skills/alpha/SKILL.md", "---\nname: alpha\ndescription: First skill.\n---\nAlpha body.\n");
        Write("skills/beta/SKILL.md", "---\nname: beta\ndescription: Second skill.\n---\nBeta body.\n");
        Write("skills/style/SKILL.md", "---\nname: style\ndescription: House style.\n---\nALWAYS USE TABS.\n");
        Write("skills/broken/SKILL.md", "---\nname: broken\n---\nBody.\n");  // no description
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    void Preset(const std::string& name, const std::string& skills_slice) {
        Write("agents/" + name + ".md", "---\nname: " + name + "\nmodel: p/m\n" + skills_slice +
                                            "---\nYou are " + name + ".\n");
    }

    void Build() {
        skills = std::make_unique<skills::SkillRegistry>(skills::SkillRegistry::Load(dir));
        models.SetAttribution("skills");
        models.Register(skills::MakeSkillsPermissionModel());
        models.ClearAttribution();
        extensions.SetAttribution("skills");
        extensions.AddDefinitionBuilder(skills::kSkillToolName,
                                        skills::MakeSkillDefinitionBuilder(*skills));
        extensions.AddPromptAppendix(skills::MakePreloadAppendix(*skills));
        extensions.ClearAttribution();
        registry = std::make_unique<AgentPresetRegistry>(
            dir, config::LoadSettingsConfig(dir / "settings.json"));
        registry->SetPermissionModels(&models);
        registry->SetExtensions(&extensions);
    }

    std::string Listing(const agent::AgentPreset& preset) const {
        const auto it = preset.tool_definition_overrides.find("skill");
        return it == preset.tool_definition_overrides.end() ? std::string("<none>")
                                                            : it->second.description;
    }
};

std::string NameDoc(const agent::AgentPreset& preset) {
    const auto it = preset.tool_definition_overrides.find("skill");
    if (it == preset.tool_definition_overrides.end()) return "<none>";
    return it->second.input_schema["properties"]["name"]["description"].get<std::string>();
}

}  // namespace

TEST_CASE("allowed skills render into the skill tool's per-preset definition, sorted",
          "[skills_plugin]") {
    SkillsHarness h;
    // beta FIRST on purpose: the listing comes out sorted (cached prefix).
    h.Preset("build", "plugins:\n  skills: {permissions: [beta, alpha]}\n");
    h.Build();
    const auto preset = h.registry->Resolve("build");
    CHECK(h.Listing(preset) == skills::MakeSkillToolDefinition().description +
                                   "\n\nAvailable skills:\n- alpha: First skill.\n- beta: Second skill.");
    // Listed skills are not in the system prompt.
    CHECK(preset.system_prompt.find("Available skills") == std::string::npos);
}

TEST_CASE("a preset that may load no skill, listed or saved, gets no skill tool",
          "[skills_plugin]") {
    SkillsHarness h;
    // Unknown and not-loaded names resolve out; nothing usable remains, and
    // a skill saved during the session would be denied too.
    h.Preset("build", "plugins:\n  skills:\n    permissions:\n      broken: allow\n      typo: allow\n"
                      "      \"@learned\": deny\n");
    h.Preset("preloads", "plugins:\n  skills:\n    permissions:\n      \"@learned\": preload\n");
    h.Build();
    CHECK(h.Listing(h.registry->Resolve("build")).empty());  // withheld (empty-named)
    CHECK(h.Listing(h.registry->Resolve("preloads")).empty());
}

TEST_CASE("with learned skills allowed, an empty listing still gets the skill tool",
          "[skills_plugin]") {
    // A session that starts with no skill may save one (memory), and has
    // nothing to load it with unless the tool is there.
    SkillsHarness h;
    h.Preset("build", "plugins:\n  skills: {permissions: [broken, typo]}\n");  // @learned: allow by default
    h.Preset("plain", "");
    h.Preset("asks", "plugins:\n  skills:\n    permissions:\n      \"@learned\": ask\n");
    h.Build();
    for (const char* name : {"build", "plain", "asks"}) {
        INFO(name);
        const auto preset = h.registry->Resolve(name);
        CHECK(h.Listing(preset) ==
              skills::MakeSkillToolDefinition().description + "\n\nNo skill is listed yet.");
        CHECK(NameDoc(preset).find("a skill saved during this session") != std::string::npos);
    }
}

TEST_CASE("the wildcard lists every loaded skill; specific beats it; deny resolves out",
          "[skills_plugin]") {
    SkillsHarness h;
    h.Preset("build",
             "plugins:\n  skills:\n    permissions:\n      \"*\": ask\n      alpha: allow\n      beta: deny\n");
    h.Build();
    const std::string listing = h.Listing(h.registry->Resolve("build"));
    CHECK(listing.find("- alpha: First skill.\n") != std::string::npos);
    CHECK(listing.find("- style: House style. (asks before loading)") != std::string::npos);
    CHECK(listing.find("beta") == std::string::npos);
    CHECK(listing.find("broken") == std::string::npos);
}

TEST_CASE("a preloaded skill ships its body in the system prompt and is not listed",
          "[skills_plugin]") {
    SkillsHarness h;
    h.Preset("build", "plugins:\n  skills:\n    permissions:\n      style: preload\n      alpha: allow\n");
    h.Build();
    const auto preset = h.registry->Resolve("build");
    CHECK(preset.system_prompt.find("<context-section title=\"Preloaded skill: style\" source=\"") !=
          std::string::npos);
    CHECK(preset.system_prompt.find("ALWAYS USE TABS.") != std::string::npos);
    CHECK(h.Listing(preset).find("style") == std::string::npos);
    CHECK(h.Listing(preset).find("- alpha:") != std::string::npos);
}

TEST_CASE("a subagent's skills are its own preset's", "[skills_plugin]") {
    // Role is not inherited: resolved for a child session, a preset preloads
    // what it says, whatever the session that starts it has.
    SkillsHarness h;
    h.Preset("child", "plugins:\n  skills:\n    permissions:\n      \"*\": preload\n");
    h.Build();
    const auto child = h.registry->Resolve("child", {}, /*for_child=*/true);
    for (const char* body : {"Alpha body.", "Beta body.", "ALWAYS USE TABS."}) {
        CHECK(child.system_prompt.find(body) != std::string::npos);
    }
}

TEST_CASE("a preset resolved for a trusted project advertises that project's skills",
          "[skills_plugin][project]") {
    SkillsHarness h;
    h.Preset("build", "plugins:\n  skills: {permissions: [\"*\"]}\n");
    h.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    h.Write("proj/.minimal/skills/gamma/SKILL.md", "---\nname: gamma\ndescription: Project.\n---\nG.\n");
    h.Build();
    const auto project_root = h.dir / "proj";
    CHECK(h.Listing(h.registry->Resolve("build", project_root)).find("- gamma: Project.") !=
          std::string::npos);
    // Without project scope the project's skill is not advertised.
    CHECK(h.Listing(h.registry->Resolve("build")).find("gamma") == std::string::npos);
}

TEST_CASE("the name parameter offers skills saved mid-session only where the gate loads them",
          "[skills_plugin]") {
    // A skill saved after the preset resolved is not in the listing; the
    // parameter is where the model learns it may still load one by name --
    // and a promise the gate refuses sends it calling into a denial.
    SkillsHarness h;
    h.Preset("build", "plugins:\n  skills: {permissions: [alpha]}\n");  // @learned: allow by default
    h.Preset("asks", "plugins:\n  skills:\n    permissions:\n      alpha: allow\n      \"@learned\": ask\n");
    h.Preset("denies", "plugins:\n  skills:\n    permissions:\n      alpha: allow\n      \"@learned\": deny\n");
    h.Preset("preloads",
             "plugins:\n  skills:\n    permissions:\n      alpha: allow\n      \"@learned\": preload\n");
    h.Build();
    const std::string saved = "a skill saved during this session";

    const auto build = h.registry->Resolve("build");
    CHECK(NameDoc(build).find(saved) != std::string::npos);
    CHECK(NameDoc(build).find("asks") == std::string::npos);
    CHECK(NameDoc(h.registry->Resolve("asks")).find(saved + " (it asks before loading)") !=
          std::string::npos);
    CHECK(NameDoc(h.registry->Resolve("denies")).find(saved) == std::string::npos);
    CHECK(NameDoc(h.registry->Resolve("preloads")).find(saved) == std::string::npos);

    // A subagent's load passes its own gate alone: the same promise.
    CHECK(NameDoc(h.registry->Resolve("build", {}, /*for_child=*/true)) == NameDoc(build));
}

TEST_CASE("the built plugin reports a project's skills to the trust prompt", "[skills_plugin]") {
    // The ABI entry the trust prompt calls, through the loader that calls it.
    testing::TempDir tempdir;
    const auto root = tempdir.path() / "proj";
    for (const char* skill : {".minimal/skills/one", ".claude/skills/two"}) {
        std::filesystem::create_directories(root / skill);
        std::ofstream(root / skill / "SKILL.md") << "---\ndescription: d.\n---\nBody.\n";
    }
    std::filesystem::create_directories(root / ".git");
    std::ofstream(root / ".git" / "HEAD") << "ref: refs/heads/main\n";

    plugins::PluginLoader loader{plugins::HostRegistries{}};
    common::PluginFileCandidate candidate;
    candidate.file =
        std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / "skills" / "skills.so";
    candidate.provenance = common::PluginProvenance::Bundled;
    candidate.enabled = true;
    const auto records = loader.LoadAll({candidate});
    REQUIRE(records.size() == 1);
    INFO(records.front().error);
    REQUIRE(records.front().error.empty());

    std::vector<config::ProjectContentCount> out;
    loader.DescribeProjectContent(root, out);
    REQUIRE(out.size() == 1);
    CHECK(out.front().singular == "skill");
    CHECK(out.front().plural == "skills");
    CHECK(out.front().count == 2);
}

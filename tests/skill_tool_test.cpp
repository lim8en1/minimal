#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

#include "minimal/common/logger.hpp"
#include "permissions_brief.hpp"
#include "skill_access.hpp"
#include "skills/permission.hpp"
#include "skill_registry.hpp"
#include "skill_tool.hpp"
#include "skills_model.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::skills;
using namespace minimal::tools;

namespace {

// Unique per process: catch_discover_tests runs every TEST_CASE as its own
// ctest entry, so a fixed path would be wiped out from under a concurrent run
// of this very file (ctest -j).
struct TempConfigDir {
    testing::TempDir tempdir;
    std::filesystem::path dir = tempdir.path();

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }
};

// Two healthy skills, one learned one and one broken one -- enough surface to
// exercise every branch of the error ladder and the `@learned` selector.
void WriteDefaultSkills(const std::filesystem::path& config_dir) {
    auto write = [&config_dir](const std::string& relative, const std::string& contents) {
        const auto path = config_dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    };
    write("skills/alpha/SKILL.md",
          "---\nname: alpha\ndescription: First skill.\n---\nAlpha body.\n");
    write("skills/beta/SKILL.md",
          "---\nname: beta\ndescription: Second skill.\n---\nBeta body.\n");
    write("skills/taught/SKILL.md",
          "---\nname: taught\ndescription: Learned skill.\nlearned: true\n---\nTaught body.\n");
    // Missing description -> not loaded, with a reason.
    write("skills/broken/SKILL.md", "---\nname: broken\n---\nBody.\n");
}

SkillRegistry LoadDefaultSkills(const std::filesystem::path& config_dir) {
    WriteDefaultSkills(config_dir);
    return SkillRegistry::Load(config_dir);
}

struct SkillFixture {
    TempConfigDir config;
    SkillRegistry registry;
    SkillTool tool;

    // Member initialisation order is declaration order: config, then the
    // snapshot taken from it, then the tool bound to that snapshot.
    SkillFixture() : registry(LoadDefaultSkills(config.dir)), tool(registry) {}

    ToolContext MakeContext() const {
        ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = config.dir;
        return ctx;
    }
};

}  // namespace

TEST_CASE("SkillTool spec: name and the input schema", "[skill_tool]") {
    SkillFixture fixture;

    const ToolSpec& spec = fixture.tool.spec();
    CHECK(spec.name == "skill");
    CHECK(spec.definition.name == "skill");
    CHECK_FALSE(spec.definition.description.empty());
    CHECK(spec.definition.input_schema.at("type") == "object");
    CHECK(spec.definition.input_schema.at("required") == nlohmann::json::array({"name"}));
    CHECK(spec.definition.input_schema.at("properties").at("name").at("type") == "string");
}

TEST_CASE("SkillTool returns the SKILL.md body verbatim, frontmatter stripped, with a header "
          "naming the skill directory",
          "[skill_tool]") {
    SkillFixture fixture;
    ToolContext ctx = fixture.MakeContext();

    const ToolResult result = fixture.tool.execute({{"name", "alpha"}}, ctx);

    CHECK_FALSE(result.is_error);
    // The header points at the skill's directory (sibling supporting files live
    // there); the body itself is unchanged after the blank-line separator. The
    // registry canonicalizes the project root before scanning it, so the path is
    // compared canonically too (symlinked /var -> /private/var on macOS).
    CHECK(result.content_text ==
          "skill directory: " +
              std::filesystem::weakly_canonical(fixture.config.dir / "skills" / "alpha").string() +
              "\nFiles this skill references are in this directory. If you have a tool that "
              "reads files, open one by its absolute path.\n\n"
              "Alpha body.\n");
}

TEST_CASE("SkillTool's header names the global skill directory when the project has no overlay",
          "[skill_tool]") {
    SkillFixture fixture;
    ToolContext ctx = fixture.MakeContext();
    // A different project root: alpha is no longer a project-local skill and
    // resolves through the global registry, but its directory line must still
    // point at the real files.
    ctx.project_root = fixture.config.dir / "elsewhere";

    const ToolResult result = fixture.tool.execute({{"name", "alpha"}}, ctx);

    CHECK_FALSE(result.is_error);
    CHECK(result.content_text ==
          "skill directory: " +
              std::filesystem::weakly_canonical(fixture.config.dir / "skills" / "alpha").string() +
              "\nFiles this skill references are in this directory. If you have a tool that "
              "reads files, open one by its absolute path.\n\n"
              "Alpha body.\n");
}

TEST_CASE("SkillTool rejects a missing, non-string, or empty name", "[skill_tool]") {
    SkillFixture fixture;
    ToolContext ctx = fixture.MakeContext();

    CHECK(fixture.tool.execute({}, ctx).content_text == "missing required string field: name");
    CHECK(fixture.tool.execute({{"name", 42}}, ctx).content_text ==
          "missing required string field: name");
    CHECK(fixture.tool.execute({{"name", ""}}, ctx).content_text ==
          "missing required string field: name");
}

TEST_CASE("SkillTool reports an unknown skill as such", "[skill_tool]") {
    SkillFixture fixture;
    ToolContext ctx = fixture.MakeContext();

    const ToolResult result = fixture.tool.execute({{"name", "nope"}}, ctx);

    CHECK(result.is_error);
    CHECK(result.content_text == "unknown skill: nope");
}

TEST_CASE("SkillTool reports a not-loaded skill with its reason",
          "[skill_tool]") {
    SkillFixture fixture;
    ToolContext ctx = fixture.MakeContext();

    const ToolResult result = fixture.tool.execute({{"name", "broken"}}, ctx);

    CHECK(result.is_error);
    CHECK(result.content_text ==
          "skill 'broken' is not loaded: missing required frontmatter field: description");
}

TEST_CASE("SkillTool's disclosure offers the stable per-skill grant key",
          "[skill_tool][compat]") {
    SkillFixture fixture;
    ToolContext ctx = fixture.MakeContext();

    const auto disclosure = fixture.tool.Disclose({{"name", "beta"}}, ctx);
    CHECK(disclosure.complete);
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(disclosure.grants.front().key == "skill:beta");
}

// --- the skills permission model and per-preset access -------------------------

namespace {

PermissionAnswer Gate(const PermissionModel& model, const void* layer, const std::string& name,
                      const ToolContext& ctx, const Tool& tool) {
    const nlohmann::json input{{"name", name}};
    return model.Resolve(PermissionQuery{tool, "skill", input, ctx, layer});
}

}  // namespace

TEST_CASE("the skills model gates the skill tool per name: allow, ask, deny, preload",
          "[skill_tool][skills_model]") {
    SkillFixture fixture;
    const auto model = MakeSkillsPermissionModel();
    CHECK(model->Claims("skill"));
    CHECK_FALSE(model->Claims("read"));

    // The operator allows everything; the preset narrows per name.
    const auto layer = model->BuildLayer(
        {{"*", "allow"}}, {{"beta", "ask"}, {"secret", "deny"}, {"style", "preload"}},
        /*preset_trusted=*/true);
    const ToolContext ctx = fixture.MakeContext();
    CHECK(Gate(*model, layer.get(), "alpha", ctx, fixture.tool).mode == PermissionMode::AlwaysAllow);
    CHECK(Gate(*model, layer.get(), "beta", ctx, fixture.tool).mode == PermissionMode::Ask);
    CHECK(Gate(*model, layer.get(), "secret", ctx, fixture.tool).mode == PermissionMode::AlwaysDeny);
    // Preloaded bodies are already in the prompt: the tool is refused for them.
    CHECK(Gate(*model, layer.get(), "style", ctx, fixture.tool).mode == PermissionMode::AlwaysDeny);
    // The model's reasons name the skill, never the `skills <name>=<mode>`
    // rule syntax (docs/PLUGINS.md "What a tool tells the model").
    CHECK(Gate(*model, layer.get(), "secret", ctx, fixture.tool).model_why ==
          "a rule denies the `secret` skill");
    // True for a skill saved mid-session too, which was not preloaded yet:
    // never "is in the context", and never the `preload` setting's name.
    const std::string preload_why = Gate(*model, layer.get(), "style", ctx, fixture.tool).model_why;
    CHECK(preload_why ==
          "the `style` skill is never loaded with this tool: if it loads at all, its "
          "instructions are put in the context when a session starts, so one saved during this "
          "session is not there until the next session");
    CHECK(preload_why.find("preload") == std::string::npos);
    CHECK(Gate(*model, layer.get(), "secret", ctx, fixture.tool).why == "skills secret=deny");
    // The permissions brief's line: skill names, not the `@learned` selector
    // or the `preload` setting.
    CHECK(permissions_brief::RenderModelRules(model->DescribeForModel(layer.get())) ==
          "`skill`, by skill name: `*`=allow, learned skills=allow, `beta`=ask, "
          "`secret`=deny, `style`=deny (if it loads, its instructions are put in the context "
          "when a session starts)");

    // No slice anywhere: only the plugin's default (learned skills load), so
    // a curated skill is denied.
    const auto empty = model->BuildLayer(nullptr, nullptr, true);
    CHECK(Gate(*model, empty.get(), "alpha", ctx, fixture.tool).mode == PermissionMode::AlwaysDeny);
    CHECK_THROWS(model->BuildLayer(nullptr, {{"alpha", "sometimes"}}, true));

    // A class names no one skill: its note claims nothing of any one name.
    const auto classes = model->BuildLayer(nullptr, {{"@learned", "preload"}}, true);
    const std::string brief =
        permissions_brief::RenderModelRules(model->DescribeForModel(classes.get()));
    CHECK(brief.find("learned skills=deny (the ones that load are put in the context when a "
                     "session starts)") != std::string::npos);
    CHECK(brief.find("its instructions") == std::string::npos);
}

TEST_CASE("a project-local preset's skills slice only narrows the operator's",
          "[skill_tool][skills_model]") {
    // Regression: BuildLayer ignored preset_trusted, so a repo-shipped preset
    // could grant itself `"*": preload` and put every skill in its prompt.
    SkillFixture fixture;
    const auto model = MakeSkillsPermissionModel(&fixture.registry);
    const ToolContext ctx = fixture.MakeContext();
    const nlohmann::json operator_slice = {{"alpha", "allow"}, {"beta", "ask"}};
    const nlohmann::json widening = {{"*", "preload"},  {"alpha", "preload"}, {"beta", "allow"},
                                     {"gamma", "allow"}, {"@learned", "preload"}};
    const auto untrusted = model->BuildLayer(operator_slice, widening, /*preset_trusted=*/false);
    const auto& access = static_cast<const SkillsLayer*>(untrusted.get())->access;
    CHECK(access.at("*") == SkillMode::Deny);        // the operator names no "*"
    CHECK(access.at("alpha") == SkillMode::Allow);  // its preload is only an allow
    CHECK(access.at("beta") == SkillMode::Ask);       // never wider than the operator's ask
    CHECK(access.at("gamma") == SkillMode::Deny);     // the operator allows no curated one
    // ... but allows a learned one (its default), so a learned gamma may load.
    CHECK(static_cast<const SkillsLayer*>(untrusted.get())->ModeOf("gamma", true) ==
          SkillMode::Allow);
    CHECK(access.at("@learned") == SkillMode::Allow);  // the default allows learned skills
    // Only an operator preload lets one stand.
    const auto preloaded =
        model->BuildLayer({{"alpha", "preload"}}, {{"alpha", "preload"}}, false);
    CHECK(static_cast<const SkillsLayer*>(preloaded.get())->access.at("alpha") ==
          SkillMode::Preload);
    CHECK(Gate(*model, untrusted.get(), "beta", ctx, fixture.tool).mode == PermissionMode::Ask);
    CHECK(Gate(*model, untrusted.get(), "gamma", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysDeny);
    // Narrowing stands as written.
    const auto narrowing =
        model->BuildLayer(operator_slice, {{"alpha", "deny"}, {"beta", "deny"}}, false);
    CHECK(Gate(*model, narrowing.get(), "alpha", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysDeny);
    // A trusted preset's slice replaces the operator's entries, as before.
    const auto trusted = model->BuildLayer(operator_slice, widening, true);
    CHECK(Gate(*model, trusted.get(), "gamma", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("a project-local preset's entry is clamped as the skill it names is learned or not",
          "[skill_tool][skills_model]") {
    // Regression: the clamp took the stricter of the two lookups, so where
    // the operator's `@learned` and `*` disagree a plain name was denied
    // either way -- skills the operator does allow included.
    SkillFixture fixture;
    const auto model = MakeSkillsPermissionModel(&fixture.registry);
    const ToolContext ctx = fixture.MakeContext();
    const auto layer = model->BuildLayer({{"*", "allow"}, {"@learned", "deny"}},
                                         {{"alpha", "allow"}, {"taught", "allow"}}, false);
    CHECK(Gate(*model, layer.get(), "alpha", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysAllow);
    CHECK(Gate(*model, layer.get(), "taught", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysDeny);
    // The default (`@learned: allow`, no `*`): a learned skill's narrowing
    // stands as an ask, a curated one stays denied.
    const auto defaults = model->BuildLayer(nullptr, {{"taught", "ask"}, {"alpha", "ask"}}, false);
    CHECK(Gate(*model, defaults.get(), "taught", ctx, fixture.tool).mode == PermissionMode::Ask);
    CHECK(Gate(*model, defaults.get(), "alpha", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysDeny);
    const auto* skills = static_cast<const SkillsLayer*>(defaults.get());
    CHECK(skills->ModeOf("taught", /*learned=*/true) == SkillMode::Ask);
    CHECK(skills->ModeOf("taught", /*learned=*/false) == SkillMode::Deny);
    // Regression: /permissions and the brief showed only `access`, so the
    // learned-skill mode the gate applies was never shown.
    CHECK(model->Describe(defaults.get()).find("learned:taught=ask") != std::string::npos);
    const std::string brief =
        permissions_brief::RenderModelRules(model->DescribeForModel(defaults.get()));
    CHECK(brief.find("`taught`=deny") != std::string::npos);
    CHECK(brief.find("`taught` (if it is a learned skill)=ask") != std::string::npos);
}

TEST_CASE("@learned covers learned skills only, between a name entry and *",
          "[skill_tool][skills_model]") {
    SkillFixture fixture;
    const auto model = MakeSkillsPermissionModel(&fixture.registry);
    const ToolContext ctx = fixture.MakeContext();

    // The plugin's default every preset inherits (DefaultSkillAccess): learned
    // skills load, curated ones stay denied unless a slice grants them.
    CHECK(DefaultSkillAccess() == SkillAccess{{"@learned", SkillMode::Allow}});
    const auto defaults = model->BuildLayer(nullptr, nullptr, true);
    CHECK(Gate(*model, defaults.get(), "taught", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysAllow);
    CHECK(Gate(*model, defaults.get(), "alpha", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysDeny);
    const auto learned_only = model->BuildLayer({{"@learned", "allow"}}, nullptr, true);
    CHECK(Gate(*model, learned_only.get(), "taught", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysAllow);
    CHECK(Gate(*model, learned_only.get(), "alpha", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysDeny);

    // A name entry beats the class; the class beats "*".
    const auto layered = model->BuildLayer({{"*", "deny"}, {"@learned", "ask"}},
                                           {{"taught", "allow"}}, true);
    CHECK(Gate(*model, layered.get(), "taught", ctx, fixture.tool).mode ==
          PermissionMode::AlwaysAllow);
    const auto classed = model->BuildLayer({{"*", "deny"}, {"@learned", "ask"}}, nullptr, true);
    CHECK(Gate(*model, classed.get(), "taught", ctx, fixture.tool).mode == PermissionMode::Ask);

    // Resolution against the loaded skills expands the class the same way.
    const auto merged = fixture.registry.AllFor(fixture.config.dir);
    CHECK(ResolveForRoot({{"@learned", SkillMode::Allow}}, merged) ==
          SkillAccess{{"taught", SkillMode::Allow}});
    // Not an unknown skill to the startup lint.
    CHECK(model->LintSlices({{"@learned", "allow"}}, nullptr).empty());
}

TEST_CASE("skill access resolves against the loaded skills",
          "[skill_tool][skills_model]") {
    SkillFixture fixture;
    const auto merged = fixture.registry.AllFor(fixture.config.dir);

    // "*" expands to the LOADED skills only; denies resolve out.
    const auto resolved =
        ResolveForRoot({{"*", SkillMode::Allow}, {"beta", SkillMode::Ask}}, merged);
    CHECK(resolved == SkillAccess{{"alpha", SkillMode::Allow},
                                  {"beta", SkillMode::Ask},
                                  {"taught", SkillMode::Allow}});

    CHECK(RenderListing(resolved, merged) ==
          "Available skills:\n- alpha: First skill.\n- beta: Second skill. (asks before "
          "loading)\n- taught: Learned skill.");
    CHECK(RenderListing({}, merged).empty());

    const auto preloads =
        RenderPreloads({{"alpha", SkillMode::Preload}}, merged, fixture.config.dir);
    REQUIRE(preloads.size() == 1);
    CHECK(preloads[0].title == "Preloaded skill: alpha");
    CHECK(preloads[0].body.find("Alpha body.") != std::string::npos);
    // Regression: it named the `skill` tool, which a preset may withhold.
    CHECK(preloads[0].body.starts_with("This skill's full instructions, already loaded: do not "
                                       "load it again."));
    CHECK(preloads[0].body.find("`skill`") == std::string::npos);
    // The skill's own file, inside the root it was found from.
    CHECK(preloads[0].source.ends_with("alpha/SKILL.md"));
}

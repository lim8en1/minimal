// memory plugin tests: the entry files, the budget, the three tools, the
// Memory section, /memory and the view's endpoint. The plugin sources compile
// in directly (checklist_test's pattern); plugin.cpp and its extern "C" entry
// points stay out.

#include <filesystem>
#include <map>
#include <optional>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "memory_runtime.hpp"
#include "memory_settings.hpp"
#include "memory/permission.hpp"
#include "skill_registry.hpp"
#include "minimal/ext/skills/skill_names.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "temp_dir.hpp"

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/confirmation_broker.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/providers_types.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/tools/tool.hpp"

namespace fs = std::filesystem;
using namespace minimal::memory;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;

namespace {

class FakeTrust final : public minimal::config::ProjectTrustQuery {
public:
    bool trusted = true;
    bool Allows(const fs::path&) const override { return trusted; }
};

// A project (with .git, so it is a worktree root), a session rooted in a
// subdirectory of it, and a config dir for global entries.
struct Fixture {
    minimal::testing::TempDir temp;
    fs::path project = temp.path() / "proj";
    fs::path session_root = project / "sub";
    FakeTrust trust;
    std::shared_ptr<MemoryRuntime> rt = std::make_shared<MemoryRuntime>();

    explicit Fixture(MemorySettings settings = {}) {
        fs::create_directories(project / ".git");
        fs::create_directories(session_root);
        rt->live = std::make_shared<minimal::common::LiveValue<MemorySettings>>(settings);
        rt->config_dir = temp.path() / "config";
        rt->trust = &trust;
    }

    minimal::tools::ToolResult Run(minimal::tools::Tool& tool, const nlohmann::json& input) {
        minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = session_root;
        return tool.execute(input, ctx);
    }

    void WriteFile(const fs::path& path, const std::string& contents) {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }
};

nlohmann::json Parse(const minimal::tools::ToolResult& result) {
    return nlohmann::json::parse(result.content_text);
}

nlohmann::json Fact(const std::string& name, const std::string& description,
                    const std::string& body = "Details.", const std::string& scope = "project") {
    return {{"type", "fact"},          {"scope", scope}, {"name", name},
            {"description", description}, {"body", body},   {"pinned", false}};
}

class UnusedCatalog final : public minimal::agent::PresetCatalog {
public:
    minimal::agent::AgentPreset Resolve(const std::string&, const std::filesystem::path&,
                                        bool,
                                        const std::optional<minimal::config::ModelRef>&)
        const override {
        throw std::logic_error("unused");
    }
    std::string ResolveCompressionPrompt(const std::string&) const override {
        throw std::logic_error("unused");
    }
    std::optional<minimal::config::ModelRef> DefaultModel() const override { return std::nullopt; }
    minimal::config::ProjectTrust* project_trust() const override { return nullptr; }
    const minimal::config::ProvidersConfig& providers() const override {
        throw std::logic_error("unused");
    }
};

class UnusedBroker final : public minimal::commands::ConfirmationBroker {
    minimal::commands::ConfirmationResponse RequestConfirmation(
        const minimal::commands::ConfirmationRequest&) override {
        return {};
    }
};


}  // namespace

TEST_CASE("memory settings parse strictly with defaults", "[memory]") {
    const auto defaults = ParseMemorySettings(nlohmann::json::object());
    CHECK(defaults.budget_tokens == kDefaultBudgetTokens);
    CHECK(defaults.max_body_bytes == kDefaultMaxBodyBytes);
    CHECK(ParseMemorySettings({{"budget_tokens", 500}}).budget_tokens == 500);
    CHECK_THROWS(ParseMemorySettings({{"budget_tokens", 1}}));
    CHECK_THROWS(ParseMemorySettings({{"strategy", "auto"}}));  // the old schema is gone
    // A removed key is refused by name, with what to do instead -- not as an
    // unknown field that reads like a typo.
    for (const bool value : {true, false}) {
        CHECK_THROWS_WITH(ParseMemorySettings({{"writes_prompt", value}}),
                          ContainsSubstring("writes_prompt: was removed") &&
                              ContainsSubstring("Delete the key") &&
                              ContainsSubstring("\"memory_save\": \"ask\""));
    }
}

TEST_CASE("memory_save writes a fact file; memory_read and memory_forget find it by name",
          "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    auto read = MakeMemoryReadTool(f.rt);
    auto forget = MakeMemoryForgetTool(f.rt);
    // The plugin's spec, not the tools, says how they are permissioned: the
    // memory is the agent's own, so none of the three asks.
    const auto spec = minimal::memory::MakePermissionSpec();
    auto mode_of = [&](std::string_view tool) {
        for (const auto& entry : spec.tools) {
            if (entry.tool == tool) return entry.mode;
        }
        FAIL("no spec entry for " << tool);
        return minimal::tools::PermissionMode::AlwaysDeny;
    };
    CHECK(mode_of(save->spec().name) == minimal::tools::PermissionMode::AlwaysAllow);
    CHECK(mode_of(forget->spec().name) == minimal::tools::PermissionMode::AlwaysAllow);
    CHECK(mode_of(read->spec().name) == minimal::tools::PermissionMode::AlwaysAllow);

    const auto saved = f.Run(*save, Fact("deploy-target", "the service runs on fly.io: app adr-prod",
                                         "Staging is adr-stg."));
    REQUIRE_FALSE(saved.is_error);
    const auto body = Parse(saved);
    CHECK(body["saved"] == "deploy-target");
    CHECK(body["scope"] == "project");
    CHECK(body["budget"]["total"] == kDefaultBudgetTokens);
    CHECK_FALSE(body.contains("replaced"));

    // At the worktree root, not the session's subdirectory; parseable back.
    const fs::path file = f.project / ".minimal" / "memory" / "deploy-target.md";
    REQUIRE(fs::exists(file));
    std::ifstream in(file);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto parsed = minimal::config::parse_frontmatter_markdown(text);
    CHECK(parsed.frontmatter["description"].as<std::string>() ==
          "the service runs on fly.io: app adr-prod");
    CHECK_FALSE(parsed.frontmatter["pinned"]);

    const nlohmann::json named = {{"name", "deploy-target"}, {"scope", "project"}, {"type", "fact"}};
    const auto got = Parse(f.Run(*read, named));
    CHECK(got["body"] == "Staging is adr-stg.\n");
    CHECK(got["type"] == "fact");

    // Same name, type and scope replaces.
    CHECK(Parse(f.Run(*save, Fact("deploy-target", "moved to adr-prod-2")))["replaced"] == true);

    const auto missing = f.Run(*read, {{"name", "nope"}, {"scope", "project"}, {"type", "fact"}});
    CHECK(missing.is_error);
    CHECK_THAT(missing.content_text, ContainsSubstring("saved entries: deploy-target"));

    const auto gone = f.Run(*forget, named);
    REQUIRE_FALSE(gone.is_error);
    CHECK(Parse(gone)["budget"]["used"] == 0);
    CHECK(Parse(gone)["type"] == "fact");
    CHECK(Parse(gone)["scope"] == "project");
    CHECK_FALSE(fs::exists(file));
}

TEST_CASE("a name shared by a global and a project entry is picked by scope and type",
          "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    auto read = MakeMemoryReadTool(f.rt);
    auto forget = MakeMemoryForgetTool(f.rt);
    // The project entry first; the global one saved while the project's
    // memory is not visible (as from another project) -- both then show.
    REQUIRE_FALSE(f.Run(*save, Fact("dup", "project line", "Project body.")).is_error);
    f.trust.trusted = false;
    REQUIRE_FALSE(f.Run(*save, Fact("dup", "global line", "Global body.", "global")).is_error);
    f.trust.trusted = true;

    // Name, scope and type are required: a name alone names no entry.
    const auto unscoped = f.Run(*read, {{"name", "dup"}});
    CHECK(unscoped.is_error);
    CHECK_THAT(unscoped.content_text, ContainsSubstring("scope is required"));
    CHECK(f.Run(*forget, {{"name", "dup"}, {"scope", "project"}}).is_error);  // no type
    // A value it got wrong is named as wrong, not as missing.
    const auto misscoped = f.Run(*read, {{"name", "dup"}, {"scope", "team"}, {"type", "fact"}});
    CHECK(misscoped.is_error);
    CHECK_THAT(misscoped.content_text, ContainsSubstring("scope must be"));

    CHECK(Parse(f.Run(*read, {{"name", "dup"}, {"scope", "global"}, {"type", "fact"}}))["body"] ==
          "Global body.\n");
    const auto gone = f.Run(*forget, {{"name", "dup"}, {"scope", "project"}, {"type", "fact"}});
    REQUIRE_FALSE(gone.is_error);
    CHECK(Parse(gone)["scope"] == "project");
    CHECK_FALSE(fs::exists(f.project / ".minimal" / "memory" / "dup.md"));
    // The project entry is gone; the name in that scope now says what exists.
    const auto miss = f.Run(*read, {{"name", "dup"}, {"scope", "project"}, {"type", "fact"}});
    CHECK(miss.is_error);
    CHECK_THAT(miss.content_text, ContainsSubstring("that name is a fact (global)"));
}

TEST_CASE("memory_save validates name, description, body and pinned", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    CHECK_THAT(f.Run(*save, Fact("Bad_Name", "x")).content_text, ContainsSubstring("lowercase"));
    CHECK(f.Run(*save, Fact("double--hyphen", "x")).is_error);
    CHECK(f.Run(*save, Fact("ok", "")).is_error);
    CHECK(f.Run(*save, Fact("ok", std::string(kMaxDescriptionChars + 1, 'x'))).is_error);
    CHECK(f.Run(*save, Fact("ok", "x", "  \n ")).is_error);
    auto skill = Fact("pinned-skill", "x");
    skill["type"] = "skill";
    skill["pinned"] = true;
    CHECK_THAT(f.Run(*save, skill).content_text, ContainsSubstring("facts only"));
    CHECK(f.Run(*save, {{"type", "note"}, {"scope", "project"}}).is_error);
    CHECK(f.Run(*save, Fact("ok", "x", "b", "everywhere")).is_error);
    auto stringly = Fact("stringly-pinned", "x");
    stringly["pinned"] = "yes";
    CHECK_THAT(f.Run(*save, stringly).content_text, ContainsSubstring("pinned is required"));
    // pinned is required: an omitted one is not quietly false.
    auto no_pinned = Fact("no-pinned", "x");
    no_pinned.erase("pinned");
    CHECK_THAT(f.Run(*save, no_pinned).content_text, ContainsSubstring("pinned is required"));
    auto null_pinned = Fact("null-pinned", "x");
    null_pinned["pinned"] = nullptr;
    CHECK(f.Run(*save, null_pinned).is_error);
}

TEST_CASE("memory_save's permission disclosure never throws on a non-boolean pinned",
          "[memory]") {
    // A gated save is disclosed before execute validates it: a throw here
    // replaced the tool's own error with a generic "tool failed".
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
    auto input = Fact("deploy", "staging runs make deploy-stg");
    input["pinned"] = "yes";
    CHECK(save->Disclose(input, ctx).summary ==
          "remember fact deploy (project): staging runs make deploy-stg");
    input["pinned"] = true;
    CHECK(save->Disclose(input, ctx).summary ==
          "remember fact deploy (project, pinned): staging runs make deploy-stg");
    // The text being saved is shown, not just its one-line description: a
    // pinned body is a standing rule for every later session.
    input["body"] = "Always run `make deploy-stg`.\nNever kubectl apply.";
    CHECK(save->Disclose(input, ctx).preview == "Always run `make deploy-stg`.\nNever kubectl apply.");
}

namespace {

// The skills plugin's name lookup, as memory finds it (skill_names.hpp).
class FakeSkillNames final : public minimal::skills::SkillNames {
public:
    std::map<std::string, fs::path> declared;
    std::optional<fs::path> Find(const fs::path&, std::string_view name) const override {
        const auto it = declared.find(std::string(name));
        if (it == declared.end()) return std::nullopt;
        return it->second;
    }
};

}  // namespace

TEST_CASE("memory_save refuses a skill name whose directory exists without a SKILL.md",
          "[memory]") {
    // Supporting files a forgotten skill left behind (or anyone's directory
    // of that name): not memory's to write a SKILL.md into.
    Fixture f;
    const auto dir = f.project / ".minimal" / "skills" / "assets-only";
    fs::create_directories(dir);
    { std::ofstream(dir / "notes.txt") << "kept"; }
    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json skill = Fact("assets-only", "use the assets: when asked");
    skill["type"] = "skill";
    const auto refused = f.Run(*save, skill);
    REQUIRE(refused.is_error);
    CHECK_THAT(refused.content_text, ContainsSubstring("already exists"));
    CHECK_FALSE(fs::exists(dir / "SKILL.md"));
}

TEST_CASE("memory_save asks the skills plugin whether a skill name is taken anywhere",
          "[memory]") {
    // Memory knows only the directories it writes; a curated skill in another
    // root or scope was invisible to its guard, and a learned project skill
    // then shadowed it (taking over its access rule).
    Fixture f;
    FakeSkillNames names;
    minimal::plugins::ServiceRegistry services;
    services.Provide(std::string(minimal::skills::kSkillNamesServiceName),
                     static_cast<minimal::skills::SkillNames*>(&names));
    f.rt->services = &services;
    auto save = MakeMemorySaveTool(f.rt);

    names.declared["deploy"] = f.rt->config_dir / "skills" / "deploy" / "SKILL.md";
    nlohmann::json skill = Fact("deploy", "deploy the app: when asked to ship");
    skill["type"] = "skill";
    const auto refused = f.Run(*save, skill);
    REQUIRE(refused.is_error);
    CHECK_THAT(refused.content_text, ContainsSubstring("already exists"));
    CHECK_FALSE(fs::exists(f.project / ".minimal" / "skills" / "deploy"));

    // A free name saves; saving it again replaces memory's own skill, which
    // the skills plugin now reports at the very path being written.
    skill["name"] = "ship";
    REQUIRE_FALSE(f.Run(*save, skill).is_error);
    names.declared["ship"] = f.project / ".minimal" / "skills" / "ship" / "SKILL.md";
    const auto replaced = f.Run(*save, skill);
    REQUIRE_FALSE(replaced.is_error);
    CHECK(Parse(replaced)["replaced"] == true);
    // ...unless a nearer declaration shadows it there.
    names.declared["ship"] = f.session_root / ".claude" / "skills" / "ship" / "SKILL.md";
    CHECK(f.Run(*save, skill).is_error);
}

TEST_CASE("a saved skill is a learned SKILL.md the skills plugin loads", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json input = Fact("release-notes", "write release notes: when the user asks for them",
                                "1. git log\n2. group by area\n");
    input["type"] = "skill";
    // The note names the skill tool only for a session whose tools hold it.
    f.rt->RememberSession("s1", f.session_root, /*offers_skill=*/true);
    const auto saved = f.Run(*save, input);
    REQUIRE_FALSE(saved.is_error);
    CHECK_THAT(Parse(saved)["note"].get<std::string>(), ContainsSubstring("skill tool"));
    f.rt->RememberSession("s1", f.session_root, /*offers_skill=*/false);
    CHECK_FALSE(Parse(f.Run(*save, input)).contains("note"));

    const auto registry = minimal::skills::SkillRegistry::Load(f.rt->config_dir);
    const auto meta = registry.FindFor(f.session_root, "release-notes");
    REQUIRE(meta.has_value());
    CHECK(meta->loaded);
    CHECK(meta->learned);
    CHECK(registry.LoadBodyFor(f.session_root, "release-notes") == "1. git log\n2. group by area\n");

    // A curated skill's name is not memory's to take.
    f.WriteFile(f.project / ".minimal" / "skills" / "curated" / "SKILL.md",
                "---\ndescription: hand-written.\n---\nBody.\n");
    nlohmann::json clash = input;
    clash["name"] = "curated";
    CHECK_THAT(f.Run(*save, clash).content_text, ContainsSubstring("not saved to memory"));
    // Nor a name another entry already has.
    CHECK_THAT(f.Run(*save, Fact("release-notes", "x")).content_text,
               ContainsSubstring("taken by a skill (project)"));
}

TEST_CASE("the budget refuses a save that does not fit and lists entries by cost", "[memory]") {
    MemorySettings settings;
    settings.budget_tokens = kMinBudgetTokens;  // 400 bytes
    Fixture f(settings);
    auto save = MakeMemorySaveTool(f.rt);

    nlohmann::json pinned = Fact("house-style", "how code here is written",
                                 std::string(200, 'p'));
    pinned["pinned"] = true;
    REQUIRE_FALSE(f.Run(*save, pinned).is_error);
    REQUIRE_FALSE(f.Run(*save, Fact("small", "a short line")).is_error);

    const auto refused = f.Run(*save, Fact("one-more", std::string(150, 'd')));
    REQUIRE(refused.is_error);
    CHECK_THAT(refused.content_text, ContainsSubstring("not saved"));
    CHECK_THAT(refused.content_text, ContainsSubstring("- house-style (fact, project, pinned)"));
    CHECK(refused.content_text.find("house-style") < refused.content_text.find("small"));
    CHECK_FALSE(fs::exists(f.project / ".minimal" / "memory" / "one-more.md"));

    // Replacing an entry counts only the new version: unpinning frees room.
    pinned["pinned"] = false;
    REQUIRE_FALSE(f.Run(*save, pinned).is_error);
    CHECK_FALSE(f.Run(*save, Fact("one-more", std::string(150, 'd'))).is_error);

    // An entry bigger than the whole budget says so.
    nlohmann::json huge = Fact("huge", "x", std::string(2000, 'h'));
    huge["pinned"] = true;
    CHECK_THAT(f.Run(*save, huge).content_text, ContainsSubstring("more than the whole"));
}

TEST_CASE("one budget covers global and project entries, facts and skills", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    REQUIRE_FALSE(f.Run(*save, Fact("me", "the user prefers terse answers", "b", "global")).is_error);
    nlohmann::json skill = Fact("flow", "a workflow");
    skill["type"] = "skill";
    REQUIRE_FALSE(f.Run(*save, skill).is_error);
    REQUIRE_FALSE(f.Run(*save, Fact("here", "a project fact")).is_error);

    const auto visible = ScanVisible(f.rt->LocationsFor(f.session_root));
    REQUIRE(visible.size() == 3);
    int sum = 0;
    for (const auto& entry : visible) sum += CostTokens(entry);
    CHECK(TotalTokens(visible) == sum);
    CHECK(fs::exists(f.rt->config_dir / "memory" / "me.md"));
    // Names are unique across scopes too.
    CHECK_THAT(f.Run(*save, Fact("me", "x")).content_text, ContainsSubstring("taken by a fact (global)"));
}

TEST_CASE("an untrusted project's memory is neither shown nor written", "[memory][trust]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    REQUIRE_FALSE(f.Run(*save, Fact("local", "a project fact")).is_error);
    f.trust.trusted = false;

    const auto refused = f.Run(*save, Fact("another", "x"));
    CHECK_THAT(refused.content_text, ContainsSubstring("/trust-directory"));
    CHECK_FALSE(f.Run(*save, Fact("mine", "a global fact", "b", "global")).is_error);

    const std::string section = RenderMemorySection(*f.rt, f.session_root);
    CHECK_THAT(section, ContainsSubstring("1 saved entry that is not loaded"));
    CHECK_THAT(section, ContainsSubstring("- mine (global): a global fact"));
    CHECK(section.find("local") == std::string::npos);
    CHECK(CountProjectEntries(f.project) == 1);
}

TEST_CASE("the Memory section shows pinned bodies, fact lines and saved skills", "[memory]") {
    Fixture f;
    CHECK(RenderMemorySection(*f.rt, f.session_root).empty());  // nothing to say

    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json rule = Fact("no-force-push", "never force-push shared branches",
                               "Rebase locally; ask before rewriting shared history.");
    rule["pinned"] = true;
    REQUIRE_FALSE(f.Run(*save, rule).is_error);
    REQUIRE_FALSE(f.Run(*save, Fact("ci", "CI runs on buildkite, not GitHub Actions")).is_error);
    nlohmann::json skill = Fact("bisect", "find a regression: when a test broke recently");
    skill["type"] = "skill";
    REQUIRE_FALSE(f.Run(*save, skill).is_error);

    const std::string section = RenderMemorySection(*f.rt, f.session_root);
    CHECK_THAT(section, ContainsSubstring("Pinned facts are standing rules"));
    CHECK_THAT(section, ContainsSubstring(
                            "### no-force-push\nRebase locally; ask before rewriting shared history.\n"));
    CHECK_THAT(section, ContainsSubstring("- ci: CI runs on buildkite, not GitHub Actions\n"));
    CHECK_THAT(section, ContainsSubstring("Saved skills: bisect"));
    // Which saved skills may load is the skills plugin's rule: deferred to.
    CHECK_THAT(section, ContainsSubstring("The skill tool's list describes the saved skills this "
                                          "session may load"));
    CHECK_THAT(section, ContainsSubstring("Budget: "));
    CHECK(section.find("(global) marks") == std::string::npos);  // no global entries

    // A hand-broken file is skipped, never rendered half-parsed.
    f.WriteFile(f.project / ".minimal" / "memory" / "broken.md", "no frontmatter\n");
    CHECK(RenderMemorySection(*f.rt, f.session_root).find("broken") == std::string::npos);
}

TEST_CASE("the Memory section names only the tools the session is offered", "[memory]") {
    // A hint naming a tool the preset does not offer sends the model after a
    // call that cannot happen.
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json rule = Fact("no-force-push", "never force-push shared branches",
                               "Rebase locally; ask before rewriting shared history.");
    rule["pinned"] = true;
    REQUIRE_FALSE(f.Run(*save, rule).is_error);
    REQUIRE_FALSE(f.Run(*save, Fact("ci", "CI runs on buildkite")).is_error);
    nlohmann::json skill = Fact("bisect", "find a regression");
    skill["type"] = "skill";
    REQUIRE_FALSE(f.Run(*save, skill).is_error);

    SECTION("which tools count as offered comes from the session's permission keys") {
        const auto none = OfferedFrom({"read", "grep"});
        CHECK_FALSE(none.read);
        CHECK_FALSE(none.save);
        CHECK_FALSE(none.skill);
        const auto all = OfferedFrom({"memory_read", "memory_save", "skill"});
        CHECK(all.read);
        CHECK(all.save);
        CHECK(all.skill);
    }

    SECTION("no memory tools and no skill tool: the facts, no pointers") {
        const std::string section =
            RenderMemorySection(*f.rt, f.session_root, OfferedFrom({}));
        CHECK_THAT(section, ContainsSubstring("Facts saved in earlier sessions."));
        CHECK_THAT(section, ContainsSubstring("### no-force-push\nRebase locally"));
        CHECK_THAT(section, ContainsSubstring("- ci: CI runs on buildkite\n"));
        CHECK(section.find("memory_read") == std::string::npos);
        CHECK(section.find("skill") == std::string::npos);
        CHECK(section.find("bisect") == std::string::npos);
        CHECK(section.find("Budget") == std::string::npos);
    }

    SECTION("each pointer follows its own tool") {
        const std::string read_only =
            RenderMemorySection(*f.rt, f.session_root, OfferedFrom({"memory_read"}));
        CHECK_THAT(read_only, ContainsSubstring("read the full text with memory_read"));
        CHECK(read_only.find("Budget") == std::string::npos);

        const std::string skills_only =
            RenderMemorySection(*f.rt, f.session_root, OfferedFrom({"skill"}));
        CHECK_THAT(skills_only, ContainsSubstring("Saved skills: bisect"));
        CHECK(skills_only.find("memory_read") == std::string::npos);

        const std::string save_only =
            RenderMemorySection(*f.rt, f.session_root, OfferedFrom({"memory_save"}));
        CHECK_THAT(save_only, ContainsSubstring("Budget: "));
    }
}

TEST_CASE("the section speaks of skills only when it lists some", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    const auto all = OfferedFrom({"memory_read", "memory_save", "skill"});
    REQUIRE_FALSE(f.Run(*save, Fact("ci", "CI runs on buildkite")).is_error);
    const std::string facts_only = RenderMemorySection(*f.rt, f.session_root, all);
    CHECK_THAT(facts_only, ContainsSubstring("Facts saved in earlier sessions."));
    CHECK(facts_only.find("skill") == std::string::npos);

    // A global skill alone: no facts sentence. The skill is marked like a
    // fact -- memory_read and memory_forget take its scope -- so the legend
    // that explains the mark is there too.
    Fixture g;
    auto save_g = MakeMemorySaveTool(g.rt);
    nlohmann::json skill = Fact("bisect", "find a regression", "Steps.", "global");
    skill["type"] = "skill";
    REQUIRE_FALSE(g.Run(*save_g, skill).is_error);
    const std::string skills_only = RenderMemorySection(*g.rt, g.session_root, all);
    CHECK_THAT(skills_only, ContainsSubstring("Skills saved in earlier sessions."));
    CHECK(skills_only.find("Pinned facts") == std::string::npos);
    CHECK_THAT(skills_only, ContainsSubstring("bisect (global)"));
    CHECK_THAT(skills_only, ContainsSubstring("(global) marks"));
}

TEST_CASE("skills alone are not a section without the skill tool", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json skill = Fact("bisect", "find a regression");
    skill["type"] = "skill";
    REQUIRE_FALSE(f.Run(*save, skill).is_error);
    CHECK(RenderMemorySection(*f.rt, f.session_root, OfferedFrom({"memory_read"})).empty());
}

TEST_CASE("the section says when memory is over budget", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    REQUIRE_FALSE(f.Run(*save, Fact("a", std::string(150, 'a'))).is_error);
    f.rt->live->Set(MemorySettings{10, kDefaultMaxBodyBytes});
    // Below the floor ParseMemorySettings enforces, set directly: a budget
    // lowered after saving (or a global save made elsewhere) overflows.
    CHECK_THAT(RenderMemorySection(*f.rt, f.session_root), ContainsSubstring("over budget"));
}

TEST_CASE("the memory endpoint lists, shows and deletes for a session's project", "[memory]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    REQUIRE_FALSE(f.Run(*save, Fact("here", "a project fact", "Line one.\nLine two.")).is_error);
    REQUIRE_FALSE(f.Run(*save, Fact("there", "a global fact", "G.", "global")).is_error);
    f.WriteFile(f.project / ".minimal" / "memory" / "broken.md", "no frontmatter\n");
    auto endpoint = MakeMemoryEndpoint(f.rt);

    // Unknown session: global only.
    auto list = nlohmann::json::parse(endpoint->Call("list", R"({"session_id":"unknown"})"));
    REQUIRE(list["entries"].size() == 1);
    CHECK(list["project_root"] == "");

    // A tab with no session yet names the directory its session will start
    // in; a relative path is ignored.
    list = nlohmann::json::parse(endpoint->Call(
        "list", json{{"session_id", ""}, {"project_root", f.session_root.string()}}.dump()));
    CHECK(list["entries"].size() == 3);
    CHECK(list["project_root"] == f.project.string());
    list = nlohmann::json::parse(
        endpoint->Call("list", R"({"session_id":"","project_root":"relative/dir"})"));
    CHECK(list["entries"].size() == 1);

    f.rt->RememberSession("s1", f.session_root);
    list = nlohmann::json::parse(endpoint->Call("list", R"({"session_id":"s1"})"));
    REQUIRE(list["entries"].size() == 3);
    CHECK(list["project_trusted"] == true);
    CHECK(list["budget"]["total"] == kDefaultBudgetTokens);
    bool saw_broken = false;
    for (const auto& entry : list["entries"]) {
        if (entry["name"] == "broken") {
            saw_broken = true;
            CHECK(entry["tokens"] == 0);
            CHECK(entry.contains("error"));
        }
        if (entry["name"] == "here") CHECK(entry["preview"] == "Line one. Line two.");
    }
    CHECK(saw_broken);

    const auto got = nlohmann::json::parse(endpoint->Call(
        "get", R"({"session_id":"s1","name":"here","type":"fact","scope":"project"})"));
    CHECK(got["entry"]["body"] == "Line one.\nLine two.\n");

    const auto deleted = nlohmann::json::parse(endpoint->Call(
        "delete", R"({"session_id":"s1","name":"here","type":"fact","scope":"project"})"));
    CHECK(deleted["ok"] == true);
    CHECK_FALSE(fs::exists(f.project / ".minimal" / "memory" / "here.md"));
    CHECK(nlohmann::json::parse(endpoint->Call(
              "delete", R"({"session_id":"s1","name":"here","type":"fact","scope":"project"})"))
              ["ok"] == false);

    f.rt->ForgetSession("s1");
    CHECK(nlohmann::json::parse(endpoint->Call("list", R"({"session_id":"s1"})"))["entries"].size() ==
          1);
    CHECK(nlohmann::json::parse(endpoint->Call("nope", ""))["error"] ==
          "unknown method: nope");
}

TEST_CASE("a resumed session keeps what it recorded when the old session's end arrives late",
          "[memory][regression]") {
    // Resume reuses the session id, and the old session's end is delivered
    // asynchronously -- after the new session's context recorded its root
    // and tools. That late end used to erase them for the new session's life.
    Fixture f;
    f.rt->RememberSession("s1", f.session_root, /*offers_skill=*/false);  // the old session
    f.rt->RememberSession("s1", f.session_root, /*offers_skill=*/true);   // its resume
    f.rt->ForgetSession("s1");  // the old session's end, late
    CHECK(f.rt->OffersSkill("s1"));
    CHECK(f.rt->RootOf("s1") == f.session_root);
    f.rt->ForgetSession("s1");  // the resumed session's own end
    CHECK_FALSE(f.rt->OffersSkill("s1"));
    CHECK_FALSE(f.rt->RootOf("s1").has_value());
    f.rt->ForgetSession("s1");  // an end with nothing recorded is harmless
    CHECK_FALSE(f.rt->RootOf("s1").has_value());
}

TEST_CASE("/memory opens the view bare and answers status in text", "[memory]") {
    Fixture f;
    auto command = MakeMemoryCommand(f.rt);
    CHECK(command->RunsBesideTurn());
    minimal::commands::CommandArgs args;
    CHECK(command->DisplayFor(args) == minimal::commands::CommandDisplay::kView);
    CHECK(command->ViewHintFor(args) == "memory");
    args.positional = {"status"};
    CHECK(command->DisplayFor(args) == minimal::commands::CommandDisplay::kStatus);

    UnusedCatalog catalog;
    UnusedBroker broker;
    minimal::commands::CommandContext context(nullptr, catalog, broker,
                                              minimal::common::DefaultLogger());
    const auto status = command->Execute(context, args);
    CHECK(status.status == minimal::commands::CommandResult::Status::kOk);
    CHECK_THAT(status.message, ContainsSubstring("of 3000 tokens used"));
    CHECK_THAT(status.message, ContainsSubstring("global entries only"));
    args.positional = {"tags"};
    CHECK(command->Execute(context, args).status == minimal::commands::CommandResult::Status::kError);
}

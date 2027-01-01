// memory plugin tests: the entry files, the budget, the three tools, the
// Memory section, /memory and the view's endpoint. The plugin sources compile
// in directly (checklist_test's pattern); plugin.cpp and its extern "C" entry
// points stay out.

#include <cstdio>
#include <filesystem>
#include <functional>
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
#include "minimal/testing/temp_dir.hpp"

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/confirmation_broker.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/providers_types.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_references.hpp"

namespace fs = std::filesystem;
using namespace minimal::memory;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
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
    // The session's tool-reference renderer; unset renders plain names.
    std::function<std::string(std::string_view)> resolve_tool_references;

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
        ctx.resolve_tool_references = resolve_tool_references;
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
    std::optional<std::string> DefaultAgentPreset(const std::filesystem::path&) const override {
        return std::nullopt;
    }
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
    // A body past the read cap would save and never load back.
    CHECK(ParseMemorySettings({{"max_body_bytes", kMaxBodyBytes}}).max_body_bytes == kMaxBodyBytes);
    CHECK_THROWS(ParseMemorySettings({{"max_body_bytes", 2 * 1024 * 1024}}));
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
    std::optional<fs::path> Find(const fs::path&, std::string_view name,
                                 const minimal::config::PresetStates*) const override {
        const auto it = declared.find(std::string(name));
        if (it == declared.end()) return std::nullopt;
        return it->second;
    }
};

// Core's session support, as the memory view asks it for a session's
// project: the open sessions it lists.
class FakeSessionSupport final : public minimal::agent::SessionSupportService {
public:
    std::vector<minimal::agent::SessionListing> sessions;
    std::optional<minimal::agent::SessionLlm> LlmForSession(const std::string&) override {
        return {};
    }
    std::optional<minimal::agent::SessionLlm> ResolveModelRef(const std::string&) override {
        return {};
    }
    std::shared_ptr<const minimal::session::SessionReader> HistoryFor(
        const std::string&) override {
        return nullptr;
    }
    bool RenameSession(const std::string&, const std::string&) override { return false; }
    std::vector<minimal::agent::SessionListing> ListSessions(
        const minimal::agent::SessionListQuery& query) override {
        std::vector<minimal::agent::SessionListing> out;
        for (const auto& s : sessions) {
            if (!query.live_only || s.live) out.push_back(s);
        }
        return out;
    }
};

// A session open in `root`, as session support lists it.
minimal::agent::SessionListing OpenSession(const std::string& id, const fs::path& root) {
    minimal::agent::SessionListing listing;
    listing.session_id = id;
    listing.project_root = root.string();
    listing.live = true;
    return listing;
}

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
    // The note names the skill tool conditionally: memory keeps no record
    // of which tools a session has.
    const auto saved = f.Run(*save, input);
    REQUIRE_FALSE(saved.is_error);
    CHECK_THAT(Parse(saved)["note"].get<std::string>(),
               ContainsSubstring("if the skill tool is among your tools"));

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

TEST_CASE("memory_save's errors name memory_forget as the session calls it", "[memory]") {
    // A preset may not offer memory_forget and an alias may rename it: the
    // remedy is a tool reference, worded for a session without the tool.
    MemorySettings settings;
    settings.budget_tokens = kMinBudgetTokens;
    Fixture f(settings);
    f.resolve_tool_references = [](std::string_view text) {
        return minimal::tools::RewriteToolReferences(
            text, [](std::string_view, std::string_view name) {
                return name == "memory_forget" ? std::string("drop_memory") : std::string(name);
            });
    };
    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json pinned = Fact("first", "a rule", std::string(250, 'a'));
    pinned["pinned"] = true;
    REQUIRE_FALSE(f.Run(*save, pinned).is_error);

    nlohmann::json skill = Fact("first", "a workflow");
    skill["type"] = "skill";
    const auto taken = f.Run(*save, skill);
    REQUIRE(taken.is_error);
    CHECK_THAT(taken.content_text,
               EndsWith("choose another name, or forget that entry first (drop_memory, if you "
                        "have it)"));

    const auto full = f.Run(*save, Fact("second", std::string(190, 'b')));
    REQUIRE(full.is_error);
    CHECK_THAT(full.content_text,
               ContainsSubstring("forget an outdated or unneeded entry (drop_memory, if you "
                                 "have it)"));
    CHECK_THAT(full.content_text, !ContainsSubstring("{tool:"));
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
    CHECK_THAT(section, ContainsSubstring("1 saved fact that is not loaded"));
    CHECK_THAT(section, ContainsSubstring("- mine (global): a global fact"));
    CHECK(section.find("local") == std::string::npos);
    CHECK(CountProjectEntries(f.project) == 1);
}

TEST_CASE("a memory scan reads a bounded number of entries and counts the rest",
          "[memory][regression]") {
    // Regression: every session start and memory call read every entry file
    // in the folders, with no bound.
    Fixture f;
    const fs::path facts = f.rt->config_dir / "memory";
    const std::size_t extra = 2;
    for (std::size_t i = 0; i < kMaxEntriesScanned + extra; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "f%04zu", i);
        f.WriteFile(facts / (std::string(name) + ".md"), "---\ndescription: d\n---\nbody\n");
    }
    const Locations where = f.rt->LocationsFor(f.session_root);
    std::size_t not_loaded = 0;
    const auto entries = ScanVisible(where, &not_loaded);
    CHECK(entries.size() == kMaxEntriesScanned);
    CHECK(not_loaded == extra);
    // The first by name: the same set every time.
    CHECK(entries.front().name == "f0000");
    CHECK(entries.back().name == "f0511");

    CHECK_THAT(RenderMemorySection(*f.rt, f.session_root),
               ContainsSubstring("2 more saved entries are not loaded"));
    auto endpoint = MakeMemoryEndpoint(f.rt);
    const auto listed = nlohmann::json::parse(endpoint->Call("list", "{}"));
    CHECK(listed.at("not_loaded") == extra);
}

TEST_CASE("memory_save refuses a new entry in a folder a scan reads only in part",
          "[memory][regression]") {
    // Regression: an entry past the scan cap was written and reported saved,
    // though no session loads it and no tool can read or forget it.
    MemorySettings roomy;
    roomy.budget_tokens = 1000000;
    Fixture f(roomy);
    const fs::path facts = f.rt->config_dir / "memory";
    for (std::size_t i = 0; i < kMaxEntriesScanned; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "f%04zu", i);
        f.WriteFile(facts / (std::string(name) + ".md"), "---\ndescription: d\n---\nbody\n");
    }
    auto save = MakeMemorySaveTool(f.rt);
    const auto refused = f.Run(*save, Fact("zzz-late", "a late fact", "x", "global"));
    CHECK(refused.is_error);
    CHECK_THAT(refused.content_text,
               ContainsSubstring("would not load or would push a loaded one out"));
    CHECK_FALSE(fs::exists(facts / "zzz-late.md"));
    // A file past the cap is no loaded entry to replace: overwritten, it
    // would be reported saved and still never load.
    f.WriteFile(facts / "zzz-past.md", "---\ndescription: past\n---\nold\n");
    CHECK(f.Run(*save, Fact("zzz-past", "a late fact", "x", "global")).is_error);
    std::ifstream past(facts / "zzz-past.md");
    const std::string kept((std::istreambuf_iterator<char>(past)), std::istreambuf_iterator<char>());
    CHECK(kept.find("old") != std::string::npos);
    // Replacing one that loads is no new entry; the project's folder has room.
    CHECK_FALSE(f.Run(*save, Fact("f0003", "replaced", "x", "global")).is_error);
    CHECK_FALSE(f.Run(*save, Fact("zzz-late", "a late fact", "x", "project")).is_error);
}

TEST_CASE("a memory scan keeps only the bodies the section shows", "[memory][regression]") {
    // Regression: every scan held every entry's whole body, though only a
    // pinned fact's is shown; the rest are read when asked for.
    Fixture f;
    const fs::path facts = f.rt->config_dir / "memory";
    f.WriteFile(facts / "plain.md", "---\ndescription: d\n---\nthe plain body\n");
    f.WriteFile(facts / "pin.md", "---\ndescription: d\npinned: true\n---\nthe pinned body  \n\n");
    const auto entries = ScanVisible(f.rt->LocationsFor(f.session_root));
    REQUIRE(entries.size() == 2);
    const Entry& pin = entries[0];
    const Entry& plain = entries[1];
    REQUIRE(plain.name == "plain");
    CHECK(plain.body.empty());
    CHECK(plain.preview == "the plain body");
    CHECK(ReadBody(plain) == std::optional<std::string>("the plain body\n"));
    CHECK(pin.body_loaded);
    CHECK(ReadBody(pin) == std::optional<std::string>("the pinned body  \n\n"));
    // The cost is counted, not rendered, and matches the rendering.
    CHECK(CostBytes(pin) == RenderPinned(pin).size());
    CHECK(CostBytes(plain) == RenderLine(plain).size());
    Entry skill = plain;
    skill.type = EntryType::kSkill;
    CHECK(CostBytes(skill) == RenderLine(skill).size());

    auto read = MakeMemoryReadTool(f.rt);
    const auto got = f.Run(*read, {{"name", "plain"}, {"scope", "global"}, {"type", "fact"}});
    REQUIRE_FALSE(got.is_error);
    CHECK(Parse(got)["body"] == "the plain body\n");
    auto endpoint = MakeMemoryEndpoint(f.rt);
    const auto listed = nlohmann::json::parse(endpoint->Call("list", "{}"));
    bool previewed = false;
    for (const auto& entry : listed.at("entries")) {
        if (entry.at("name") == "plain") previewed = entry.at("preview") == "the plain body";
    }
    CHECK(previewed);
}

TEST_CASE("a hand-made entry's long description is cut to one listing line",
          "[memory][regression]") {
    // Regression: only memory_save capped a description; a file written by
    // hand put its whole description in every listing.
    Fixture f;
    f.WriteFile(f.rt->config_dir / "memory" / "long.md",
                "---\ndescription: " + std::string(kMaxDescriptionChars + 50, 'x') +
                    "\n---\nbody\n");
    const auto entries = ScanVisible(f.rt->LocationsFor(f.session_root));
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].error.empty());
    CHECK(entries[0].description == std::string(kMaxDescriptionChars, 'x'));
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
    // A pin is the user's earlier wish: what they say now overrides it.
    CHECK_THAT(section, ContainsSubstring("follow them unless the user says otherwise."));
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

TEST_CASE("over its byte cap the Memory section shows whole entries and counts the rest",
          "[memory][regression]") {
    // Core cuts an over-cap section mid-entry; a budget above the cap, or
    // entries added by hand, used to end the section halfway through a
    // pinned rule. Now the section ends on a whole entry and says how many
    // it left out, in list order: a pinned rule is never dropped for a
    // shorter line after it.
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    nlohmann::json rule = Fact("rule", "a standing rule", std::string(2000, 'r'));
    rule["pinned"] = true;
    REQUIRE_FALSE(f.Run(*save, rule).is_error);
    for (const char* name : {"fa", "fb", "fc"}) {
        REQUIRE_FALSE(f.Run(*save, Fact(name, std::string("fact ") + name + std::string(40, '.')))
                          .is_error);
    }
    const std::string full = RenderMemorySection(*f.rt, f.session_root);
    CHECK(RenderMemorySection(*f.rt, f.session_root, {}, static_cast<std::int64_t>(full.size())) ==
          full);

    const auto cap = static_cast<std::int64_t>(full.size()) - 1;
    const std::string capped = RenderMemorySection(*f.rt, f.session_root, {}, cap);
    CHECK(capped.size() <= static_cast<std::size_t>(cap));
    CHECK_THAT(capped, ContainsSubstring("### rule\n" + std::string(2000, 'r') + "\n"));
    int shown = 0;
    for (const char* name : {"fa", "fb", "fc"}) {
        const std::string line = std::string("- ") + name + ": fact " + name + std::string(40, '.') + "\n";
        if (capped.find(line) != std::string::npos) {
            ++shown;
        } else {
            CHECK(capped.find(std::string("- ") + name + ":") == std::string::npos);  // never half
        }
    }
    CHECK(shown < 3);
    CHECK_THAT(capped, EndsWith(std::to_string(3 - shown) +
                                (3 - shown == 1 ? " more entry not shown.\n"
                                                : " more entries not shown.\n")));

    // Room for a fact line but not the pinned rule before it: nothing is
    // shown, and the count says so.
    const std::string none = RenderMemorySection(*f.rt, f.session_root, {}, 600);
    CHECK(none.find("### rule") == std::string::npos);
    CHECK(none.find("- fa:") == std::string::npos);
    CHECK_THAT(none, EndsWith("4 entries not shown.\n"));
    CHECK_THAT(none, ContainsSubstring("Budget: "));
    // What the withheld entries are still leads, when it fits.
    CHECK_THAT(none, ContainsSubstring("Facts saved in earlier sessions."));
    CHECK(none.size() <= 600);
    // Too small even for that: the count alone.
    const std::string bare = RenderMemorySection(*f.rt, f.session_root, {}, 80);
    CHECK(bare.find("Facts saved") == std::string::npos);
    CHECK_THAT(bare, EndsWith("4 entries not shown.\n"));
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
        // A name another plugin declares too is keyed by its plugin.
        const auto qualified =
            OfferedFrom({"memory.memory_read", "skills.skill", "other.memory_save"});
        CHECK(qualified.read);
        CHECK(qualified.skill);
        CHECK_FALSE(qualified.save);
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

    FakeSessionSupport support;
    support.sessions = {OpenSession("s1", f.session_root)};
    minimal::plugins::ServiceRegistry services;
    services.Provide(minimal::agent::kSessionSupportServiceName,
                     static_cast<minimal::agent::SessionSupportService*>(&support));
    f.rt->services = &services;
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

    support.sessions[0].live = false;  // the session ended: global only again
    CHECK(nlohmann::json::parse(endpoint->Call("list", R"({"session_id":"s1"})"))["entries"].size() ==
          1);
    CHECK(nlohmann::json::parse(endpoint->Call("nope", ""))["error"] ==
          "unknown method: nope");
}

TEST_CASE("the memory view finds any open session's project, its context built or not",
          "[memory][regression]") {
    // The project used to be recorded when the Memory section was rendered
    // and dropped by the session's end notification: a preset without the
    // section was never found, an end for an incarnation that never
    // recorded erased its resume's record, and an end that was never
    // delivered kept the entry for the process lifetime. Core answers now,
    // and memory holds nothing per session.
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    REQUIRE_FALSE(f.Run(*save, Fact("here", "a project fact")).is_error);
    FakeSessionSupport support;
    support.sessions = {OpenSession("s1", f.session_root)};
    minimal::plugins::ServiceRegistry services;
    services.Provide(minimal::agent::kSessionSupportServiceName,
                     static_cast<minimal::agent::SessionSupportService*>(&support));
    f.rt->services = &services;
    CHECK(f.rt->RootOf("s1") == f.session_root);
    CHECK_FALSE(f.rt->RootOf("s2").has_value());
    auto endpoint = MakeMemoryEndpoint(f.rt);
    const auto list = json::parse(endpoint->Call("list", R"({"session_id":"s1"})"));
    CHECK(list["project_root"] == f.project.string());
    CHECK(list["entries"].size() == 1);
    // Without the service (an embedded host), a session resolves to nothing.
    f.rt->services = nullptr;
    CHECK_FALSE(f.rt->RootOf("s1").has_value());
}

TEST_CASE("the memory endpoint answers a mistyped field with an error, not a throw",
          "[memory][regression]") {
    Fixture f;
    auto endpoint = MakeMemoryEndpoint(f.rt);
    json out;
    REQUIRE_NOTHROW(out = json::parse(endpoint->Call("list", R"({"session_id":7})")));
    CHECK(out["error"] == "session_id must be a string");
    REQUIRE_NOTHROW(out = json::parse(endpoint->Call(
                        "get", R"({"session_id":"","name":["x"],"type":"fact","scope":"project"})")));
    CHECK(out["error"] == "name must be a string");
    REQUIRE_NOTHROW(out = json::parse(endpoint->Call(
                        "delete", R"({"session_id":"","name":"x","type":1,"scope":"project"})")));
    CHECK(out["ok"] == false);
    CHECK(out["error"] == "type must be a string");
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

TEST_CASE("a project's memory is what lies inside the project, links not followed out",
          "[memory][regression]") {
    // A cloned repository's `.minimal/memory -> /elsewhere` used to make
    // /elsewhere a read root (lifting the outside-project ask for reads), its
    // files the project's entries, and a project save a write there.
    Fixture f;
    const fs::path outside = f.temp.path() / "outside";
    f.WriteFile(outside / "leak.md", "---\ndescription: from outside\n---\nbody\n");
    fs::create_directories(f.project / ".minimal");
    fs::create_directory_symlink(outside, f.project / ".minimal" / "memory");
    const Locations where = f.rt->LocationsFor(f.session_root);
    REQUIRE(where.project_trusted);
    CHECK(ScanScope(Scope::kProject, where).empty());
    for (const auto& root : ReadRoots(where)) CHECK(root != FactsDir(Scope::kProject, where));
    auto save = MakeMemorySaveTool(f.rt);
    const auto refused = f.Run(*save, Fact("new-fact", "a project fact"));
    REQUIRE(refused.is_error);
    CHECK_THAT(refused.content_text, ContainsSubstring("outside the project"));
    CHECK_FALSE(fs::exists(outside / "new-fact.md"));

    // A link to one file inside a real memory directory is skipped too.
    fs::remove(f.project / ".minimal" / "memory");
    fs::create_directories(f.project / ".minimal" / "memory");
    fs::create_symlink(outside / "leak.md", f.project / ".minimal" / "memory" / "leak.md");
    f.WriteFile(f.project / ".minimal" / "memory" / "real.md", "---\ndescription: real\n---\nb\n");
    const auto entries = ScanScope(Scope::kProject, where);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].name == "real");
    bool lists_project_facts = false;
    for (const auto& root : ReadRoots(where)) {
        lists_project_facts = lists_project_facts || root == FactsDir(Scope::kProject, where);
    }
    CHECK(lists_project_facts);

    // And a skill whose SKILL.md links out is not the project's skill.
    f.WriteFile(outside / "SKILL.md",
                "---\nname: linked\ndescription: from outside\nlearned: true\n---\nbody\n");
    const fs::path skill_dir = SkillsDir(Scope::kProject, where) / "linked";
    fs::create_directories(skill_dir);
    fs::create_symlink(outside / "SKILL.md", skill_dir / "SKILL.md");
    for (const auto& entry : ScanScope(Scope::kProject, where)) CHECK(entry.name != "linked");
}

TEST_CASE("memory bounds what it echoes from entries it did not write", "[memory][regression]") {
    Fixture f;
    // A hand-made file name with a control byte is not spliced into context.
    f.WriteFile(f.project / ".minimal" / "memory" / "bad\x1bname.md",
                "---\ndescription: d\n---\nb\n");
    const auto entries = ScanVisible(f.rt->LocationsFor(f.session_root));
    REQUIRE(entries.size() == 1);
    CHECK_FALSE(entries[0].error.empty());
    CHECK(entries[0].name == "bad name");  // kept listed, under its folded name
    // ...a file with no frontmatter too, though it fails before its fields
    // are read; and no result names it raw.
    f.WriteFile(f.project / ".minimal" / "memory" / "raw\x1bname.md", "no frontmatter\n");
    for (const auto& entry : ScanVisible(f.rt->LocationsFor(f.session_root))) {
        CHECK(entry.name.find('\x1b') == std::string::npos);
    }
    auto reader = MakeMemoryReadTool(f.rt);
    const auto broken =
        f.Run(*reader, json{{"name", "raw name"}, {"scope", "project"}, {"type", "fact"}});
    REQUIRE(broken.is_error);
    CHECK_THAT(broken.content_text, ContainsSubstring("the entry raw name cannot be read"));
    const auto unknown =
        f.Run(*reader, json{{"name", "nope"}, {"scope", "project"}, {"type", "fact"}});
    REQUIRE(unknown.is_error);
    CHECK_THAT(unknown.content_text, ContainsSubstring("raw name"));
    CHECK(unknown.content_text.find('\x1b') == std::string::npos);
    fs::remove(f.project / ".minimal" / "memory" / "raw\x1bname.md");
    CHECK(RenderMemorySection(*f.rt, f.session_root).find('\x1b') == std::string::npos);
    // ...nor is a description's ESC or C1 CSI.
    f.WriteFile(f.project / ".minimal" / "memory" / "desc.md",
                "---\ndescription: \"a\\e[2Jb\\u009Bc\"\n---\nb\n");
    std::string description;
    for (const auto& entry : ScanVisible(f.rt->LocationsFor(f.session_root))) {
        if (entry.name == "desc") description = entry.description;
    }
    CHECK(description == "a [2Jb c");

    // An unknown name's error lists a bounded handful of the saved names.
    for (std::size_t i = 0; i < kOverBudgetListed + 5; ++i) {
        f.WriteFile(f.project / ".minimal" / "memory" / ("n" + std::to_string(i) + ".md"),
                    "---\ndescription: d\n---\nb\n");
    }
    auto read = MakeMemoryReadTool(f.rt);
    const auto missing =
        f.Run(*read, json{{"name", "nope"}, {"scope", "project"}, {"type", "fact"}});
    REQUIRE(missing.is_error);
    CHECK_THAT(missing.content_text, ContainsSubstring("more)"));
    CHECK(missing.content_text.find('\x1b') == std::string::npos);
    // ...nor the name the model asked for.
    const auto escaped =
        f.Run(*read, json{{"name", "no\x1b[2Jpe"}, {"scope", "project"}, {"type", "fact"}});
    REQUIRE(escaped.is_error);
    CHECK(escaped.content_text.find('\x1b') == std::string::npos);

    // The approval summary bounds the description as execute does.
    auto save = MakeMemorySaveTool(f.rt);
    minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
    const auto disclosure = save->Disclose(Fact("x", std::string(5000, 'd')), ctx);
    CHECK(disclosure.summary.size() < 5000);
}

TEST_CASE("the Memory section's legend describes only what it shows", "[memory][regression]") {
    // With nothing pinned it still stated the pin rule, and with every fact
    // pinned it still pointed at one-line summaries.
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    REQUIRE_FALSE(f.Run(*save, Fact("ci", "CI runs on buildkite")).is_error);
    std::string section = RenderMemorySection(*f.rt, f.session_root);
    CHECK(section.find("Pinned facts") == std::string::npos);
    CHECK_THAT(section, ContainsSubstring("Each fact is shown as its one-line description"));

    Fixture pinned_only;
    auto pin = MakeMemorySaveTool(pinned_only.rt);
    nlohmann::json rule = Fact("no-force-push", "never force-push", "Rebase locally.");
    rule["pinned"] = true;
    REQUIRE_FALSE(pinned_only.Run(*pin, rule).is_error);
    section = RenderMemorySection(*pinned_only.rt, pinned_only.session_root);
    CHECK_THAT(section, ContainsSubstring("Pinned facts are standing rules"));
    CHECK(section.find("one-line description") == std::string::npos);
}

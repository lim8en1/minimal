// memory scopes per preset (`plugins: {memory: {options: {scopes: {...}}}}`): the
// strict slice, each tool's `scope` enum and whether it is offered at all,
// the refusal of a call that names a scope the preset does not allow, the
// Memory section, and the learned skills the skill tool lists -- each
// combination the preset can set.

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "memory_runtime.hpp"
#include "memory_scopes.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "skill_registry.hpp"
#include "skill_tool.hpp"
#include "skills_model.hpp"
#include "skills_preset.hpp"

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/ext/skills/learned_visibility.hpp"
#include "minimal/ext/skills/skill_names.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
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

// A project with a global and a project fact, and a global and a project
// learned skill, saved with the default (every scope) rules.
struct Fixture {
    minimal::testing::TempDir temp;
    fs::path project = temp.path() / "proj";
    fs::path session_root = project / "sub";
    FakeTrust trust;
    std::shared_ptr<MemoryRuntime> rt = std::make_shared<MemoryRuntime>();

    Fixture() {
        fs::create_directories(project / ".git");
        fs::create_directories(session_root);
        rt->live = std::make_shared<minimal::common::LiveValue<MemorySettings>>(MemorySettings{});
        rt->config_dir = temp.path() / "config";
        rt->trust = &trust;
        auto save = MakeMemorySaveTool(rt);
        REQUIRE_FALSE(Run(*save, Entry("proj-fact", "fact", "project")).is_error);
        REQUIRE_FALSE(Run(*save, Entry("user-pref", "fact", "global")).is_error);
        REQUIRE_FALSE(Run(*save, Entry("proj-skill", "skill", "project")).is_error);
        REQUIRE_FALSE(Run(*save, Entry("user-skill", "skill", "global")).is_error);
    }

    static json Entry(const std::string& name, const std::string& type, const std::string& scope) {
        return {{"type", type},  {"scope", scope},          {"name", name},
                {"description", name + " line"}, {"body", "Body."}, {"pinned", false}};
    }
    static json Named(const std::string& name, const std::string& type, const std::string& scope) {
        return {{"name", name}, {"type", type}, {"scope", scope}};
    }

    // A call as a session on a preset with these memory options makes it:
    // the scopes bound as the preset's resolve binds them, handed over as
    // ToolContext::preset_state (null: the preset sets none).
    // `root`: the session's; empty for a session with no project bound.
    minimal::tools::ToolResult Run(minimal::tools::Tool& tool, const json& input,
                                   const json* slice = nullptr,
                                   std::optional<fs::path> root = std::nullopt) {
        minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = root.value_or(session_root);
        const minimal::config::PresetState state = Bind(slice);
        ctx.preset_state = state.get();
        return tool.execute(input, ctx);
    }

    static minimal::config::PresetState Bind(const json* slice) {
        const std::string key = "test";
        return MakeScopesBinder()(minimal::agent::PresetStateContext{key, slice});
    }
};

json Slice(const std::string& global, const std::string& project) {
    return {{"scopes", {{"global", global}, {"project", project}}}};
}

ScopeRules Rules(const std::string& global, const std::string& project) {
    const json slice = Slice(global, project);
    return ParseScopeRules(&slice);
}

json ScopeEnum(const minimal::llm::ToolDefinition& def) {
    return def.input_schema["properties"]["scope"]["enum"];
}

// What a session on these rules is offered, as the section learns it.
OfferedMemoryTools OfferedUnder(const ScopeRules& rules) {
    std::vector<std::string> keys{"skill"};
    if (!MemoryReadDefinition(rules).name.empty()) keys.emplace_back("memory_read");
    if (!MemorySaveDefinition(rules).name.empty()) keys.emplace_back("memory_save");
    if (!MemoryForgetDefinition(rules).name.empty()) keys.emplace_back("memory_forget");
    return OfferedFrom(keys);
}

// Model-visible text names no config: not the slice, its keys or values.
void CheckNamesNoConfig(const std::string& text) {
    // ("scopes" alone is plain English in memory_save's description.)
    for (const char* word : {"tool_config", "plugins:", "\"scopes\"", "read_write", "preset",
                             "\"off\"", " off ", "\"read\""}) {
        INFO(word);
        CHECK(text.find(word) == std::string::npos);
    }
}

std::string Section(Fixture& f, const ScopeRules& rules) {
    std::string text = RenderMemorySection(*f.rt, f.session_root, OfferedUnder(rules), 0, rules);
    CheckNamesNoConfig(text);
    return text;
}

}  // namespace

TEST_CASE("a preset's memory slice parses strictly", "[memory][memory_scopes]") {
    const auto defaults = ParseScopeRules(nullptr);
    CHECK(defaults.global == ScopeAccess::kReadWrite);
    CHECK(defaults.project == ScopeAccess::kReadWrite);
    const json empty = json::object();
    CHECK(ParseScopeRules(&empty).global == ScopeAccess::kReadWrite);
    // One scope named: the other keeps its default.
    const json only_global = {{"scopes", {{"global", "read"}}}};
    CHECK(ParseScopeRules(&only_global).global == ScopeAccess::kRead);
    CHECK(ParseScopeRules(&only_global).project == ScopeAccess::kReadWrite);
    CHECK(Rules("off", "read").global == ScopeAccess::kOff);
    CHECK(Rules("off", "read").project == ScopeAccess::kRead);

    const json bad_value = Slice("write", "read");
    CHECK_THROWS_WITH(ParseScopeRules(&bad_value),
                      ContainsSubstring("plugins: memory: options.scopes.global must be off, read or "
                                        "read_write, got \"write\""));
    const json bool_value = {{"scopes", {{"project", true}}}};
    CHECK_THROWS_WITH(ParseScopeRules(&bool_value),
                      ContainsSubstring("scopes.project must be off, read or read_write"));
    const json bad_scope = {{"scopes", {{"team", "read"}}}};
    CHECK_THROWS_WITH(ParseScopeRules(&bad_scope), ContainsSubstring("unknown scope 'team'"));
    const json bad_key = {{"scope", {{"global", "read"}}}};
    CHECK_THROWS_WITH(ParseScopeRules(&bad_key), ContainsSubstring("unknown key 'scope'"));
    const json not_map = json::array({"global"});
    CHECK_THROWS_WITH(ParseScopeRules(&not_map), ContainsSubstring("must be a map"));
    const json scopes_not_map = {{"scopes", "read"}};
    CHECK_THROWS_WITH(ParseScopeRules(&scopes_not_map),
                      ContainsSubstring("plugins: memory: options.scopes must be a map"));
    // Bound once per preset: no options, no state -- the defaults; a
    // malformed slice fails the binding (the preset's resolve).
    CHECK(Fixture::Bind(nullptr) == nullptr);
    CHECK(ScopeRulesOf(nullptr).global == ScopeAccess::kReadWrite);
    const json off = Slice("off", "read_write");
    const auto bound = Fixture::Bind(&off);
    REQUIRE(bound != nullptr);
    CHECK(ScopeRulesOf(bound.get()).global == ScopeAccess::kOff);
    CHECK_THROWS_WITH(Fixture::Bind(&bad_value), ContainsSubstring("scopes.global"));
}

TEST_CASE("each memory tool's scope enum lists only what the preset allows it",
          "[memory][memory_scopes]") {
    const auto offers = [](const minimal::llm::ToolDefinition& def) { return !def.name.empty(); };

    SECTION("the default: both scopes everywhere, as before") {
        const ScopeRules rules;
        CHECK(ScopeEnum(MemorySaveDefinition(rules)) == json({"project", "global"}));
        CHECK(ScopeEnum(MemoryReadDefinition(rules)) == json({"project", "global"}));
        CHECK(ScopeEnum(MemoryForgetDefinition(rules)) == json({"project", "global"}));
        // The tools' static definitions are the default rules' definitions.
        Fixture f;
        CHECK(MakeMemorySaveTool(f.rt)->spec().definition.input_schema ==
              MemorySaveDefinition(rules).input_schema);
        CHECK(MakeMemoryForgetTool(f.rt)->spec().definition.input_schema ==
              MemoryForgetDefinition(rules).input_schema);
    }
    SECTION("read-only global: read both, save and forget the project's") {
        const auto rules = Rules("read", "read_write");
        CHECK(ScopeEnum(MemoryReadDefinition(rules)) == json({"project", "global"}));
        CHECK(ScopeEnum(MemorySaveDefinition(rules)) == json({"project"}));
        CHECK(ScopeEnum(MemoryForgetDefinition(rules)) == json({"project"}));
        const auto doc = MemorySaveDefinition(rules)
                             .input_schema["properties"]["scope"]["description"]
                             .get<std::string>();
        CHECK_THAT(doc, ContainsSubstring("the only scope this session saves to"));
        CHECK(doc.find("global") == std::string::npos);
        CHECK_THAT(MemorySaveDefinition(rules).description,
                   ContainsSubstring("This session saves only this project's entries"));
        CHECK(MemorySaveDefinition(ScopeRules{}).description.find("This session saves only") ==
              std::string::npos);
        CHECK_THAT(MemoryForgetDefinition(rules)
                       .input_schema["properties"]["scope"]["description"]
                       .get<std::string>(),
                   ContainsSubstring("does not mark (global)"));
    }
    SECTION("project only: global is in no enum") {
        const auto rules = Rules("off", "read_write");
        CHECK(ScopeEnum(MemoryReadDefinition(rules)) == json({"project"}));
        CHECK(ScopeEnum(MemorySaveDefinition(rules)) == json({"project"}));
        CHECK(ScopeEnum(MemoryForgetDefinition(rules)) == json({"project"}));
    }
    SECTION("global only for saving: its rule against project content stays") {
        const auto rules = Rules("read_write", "read");
        CHECK(ScopeEnum(MemorySaveDefinition(rules)) == json({"global"}));
        CHECK(ScopeEnum(MemoryForgetDefinition(rules)) == json({"global"}));
        CHECK(ScopeEnum(MemoryReadDefinition(rules)) == json({"project", "global"}));
        CHECK_THAT(MemorySaveDefinition(rules).description,
                   ContainsSubstring("This session saves only global entries"));
        CHECK_THAT(MemoryForgetDefinition(rules)
                       .input_schema["properties"]["scope"]["description"]
                       .get<std::string>(),
                   ContainsSubstring("only entries the Memory section marks (global)"));
        CHECK_THAT(MemorySaveDefinition(rules)
                       .input_schema["properties"]["scope"]["description"]
                       .get<std::string>(),
                   ContainsSubstring("never anything that names or depends on this project"));
    }
    SECTION("global only, the project's off") {
        const auto rules = Rules("read_write", "off");
        CHECK(ScopeEnum(MemoryReadDefinition(rules)) == json({"global"}));
        CHECK(ScopeEnum(MemorySaveDefinition(rules)) == json({"global"}));
        CHECK(ScopeEnum(MemoryForgetDefinition(rules)) == json({"global"}));
    }
    SECTION("the project's read-only and global off: memory_read alone") {
        const auto rules = Rules("off", "read");
        CHECK(ScopeEnum(MemoryReadDefinition(rules)) == json({"project"}));
        CHECK_FALSE(offers(MemorySaveDefinition(rules)));
        CHECK_FALSE(offers(MemoryForgetDefinition(rules)));
    }
    SECTION("no definition names the config") {
        for (const auto& rules : {ScopeRules{}, Rules("read", "read_write"),
                                  Rules("read_write", "read"), Rules("off", "read")}) {
            for (const auto& def : {MemorySaveDefinition(rules), MemoryReadDefinition(rules),
                                    MemoryForgetDefinition(rules)}) {
                CheckNamesNoConfig(def.description + def.input_schema.dump());
            }
        }
    }
    SECTION("read-only everything: memory_save and memory_forget are not offered") {
        const auto rules = Rules("read", "read");
        CHECK(offers(MemoryReadDefinition(rules)));
        CHECK_FALSE(offers(MemorySaveDefinition(rules)));
        CHECK_FALSE(offers(MemoryForgetDefinition(rules)));
    }
    SECTION("all off: no memory tool is offered") {
        const auto rules = Rules("off", "off");
        CHECK_FALSE(offers(MemoryReadDefinition(rules)));
        CHECK_FALSE(offers(MemorySaveDefinition(rules)));
        CHECK_FALSE(offers(MemoryForgetDefinition(rules)));
    }
}

TEST_CASE("a call naming a scope the preset does not allow is refused",
          "[memory][memory_scopes]") {
    Fixture f;
    auto save = MakeMemorySaveTool(f.rt);
    auto read = MakeMemoryReadTool(f.rt);
    auto forget = MakeMemoryForgetTool(f.rt);
    // The tools read their own options at each call.

    SECTION("read-only global") {
        const json slice = Slice("read", "read_write");
        const auto refused = f.Run(*save, Fixture::Entry("new-pref", "fact", "global"), &slice);
        CHECK(refused.is_error);
        CHECK(refused.content_text ==
              "scope \"global\" is not available to this tool in this session; use \"project\"");
        CHECK_FALSE(fs::exists(f.rt->config_dir / "memory" / "new-pref.md"));
        CHECK(f.Run(*forget, Fixture::Named("user-pref", "fact", "global"), &slice).is_error);
        CHECK(fs::exists(f.rt->config_dir / "memory" / "user-pref.md"));
        // What it does allow still works.
        CHECK_FALSE(f.Run(*read, Fixture::Named("user-pref", "fact", "global"), &slice).is_error);
        CHECK_FALSE(f.Run(*save, Fixture::Entry("new-fact", "fact", "project"), &slice).is_error);
        CHECK_FALSE(f.Run(*forget, Fixture::Named("new-fact", "fact", "project"), &slice).is_error);
    }
    SECTION("global off: not read either, and its entries do not count") {
        const json slice = Slice("off", "read_write");
        const auto hidden = f.Run(*read, Fixture::Named("user-pref", "fact", "global"), &slice);
        CHECK(hidden.is_error);
        CHECK_THAT(hidden.content_text, ContainsSubstring("not available to this tool"));
        // A project name that a global entry has is free here: the global
        // one is not part of this session's memory.
        const auto saved = f.Run(*save, Fixture::Entry("user-pref", "fact", "project"), &slice);
        REQUIRE_FALSE(saved.is_error);
        const auto used = json::parse(saved.content_text)["budget"]["used"].get<int>();
        CHECK(used < TotalTokens(ScanVisible(f.rt->LocationsFor(f.session_root))));
    }
    SECTION("read-only everything: nothing is saved or forgotten") {
        const json slice = Slice("read", "read");
        const auto refused = f.Run(*save, Fixture::Entry("x", "fact", "project"), &slice);
        CHECK(refused.content_text == "this tool is not available in this session");
        CHECK(f.Run(*forget, Fixture::Named("proj-fact", "fact", "project"), &slice).is_error);
        CHECK_FALSE(f.Run(*read, Fixture::Named("proj-fact", "fact", "project"), &slice).is_error);
    }
    SECTION("read-only project: saves go global, the refusal says so") {
        const json slice = Slice("read_write", "read");
        const auto refused = f.Run(*save, Fixture::Entry("x", "fact", "project"), &slice);
        CHECK(refused.content_text ==
              "scope \"project\" is not available to this tool in this session; use \"global\"");
        // A malformed scope names only what this tool may use.
        CHECK(f.Run(*save, Fixture::Entry("x", "fact", "team"), &slice).content_text ==
              "scope must be \"global\"");
        CHECK(f.Run(*forget, Fixture::Named("x", "fact", "team"), &slice).content_text ==
              "scope must be \"global\"");
        // A name taken by an entry it may not forget: no advice to forget it.
        const auto taken = f.Run(*save, Fixture::Entry("proj-fact", "fact", "global"), &slice);
        CHECK(taken.is_error);
        CHECK_THAT(taken.content_text, ContainsSubstring("taken by a fact (project)"));
        CHECK(taken.content_text.find("forget") == std::string::npos);
        // Where it may, the advice stays.
        CHECK_THAT(f.Run(*save, Fixture::Entry("proj-fact", "fact", "global")).content_text,
                   ContainsSubstring("forget that entry first"));
    }
    SECTION("no project bound: the error offers global only where it is writable") {
        const json slice = Slice("read", "read_write");
        CHECK(f.Run(*save, Fixture::Entry("x", "fact", "project"), &slice, fs::path()).content_text ==
              "no project is bound to this session, so nothing can be saved");
        CHECK(f.Run(*save, Fixture::Entry("x", "fact", "project"), nullptr, fs::path())
                  .content_text == "no project is bound to this session; use scope \"global\"");
    }
    SECTION("untrusted project, global off: the error offers no global way out") {
        f.trust.trusted = false;
        const json slice = Slice("off", "read_write");
        const auto refused = f.Run(*save, Fixture::Entry("x", "fact", "project"), &slice);
        CHECK(refused.is_error);
        CHECK_THAT(refused.content_text, ContainsSubstring("/trust-directory"));
        CHECK(refused.content_text.find("global") == std::string::npos);
        // With global writable, it still points there.
        CHECK_THAT(f.Run(*save, Fixture::Entry("x", "fact", "project")).content_text,
                   ContainsSubstring("scope \"global\""));
    }
}

TEST_CASE("the Memory section shows the scopes the preset reads and says what it cannot change",
          "[memory][memory_scopes]") {
    Fixture f;

    SECTION("the default: everything, no read-only note") {
        const auto section = Section(f, ScopeRules{});
        CHECK_THAT(section, ContainsSubstring("- user-pref (global): user-pref line"));
        CHECK_THAT(section, ContainsSubstring("- proj-fact: proj-fact line"));
        CHECK(section.find("read-only") == std::string::npos);
    }
    SECTION("read-only global: shown, and said to be read-only") {
        const auto section = Section(f, Rules("read", "read_write"));
        CHECK_THAT(section, ContainsSubstring("- user-pref (global): user-pref line"));
        CHECK_THAT(section, ContainsSubstring("user-skill (global)"));
        CHECK_THAT(section, ContainsSubstring("Budget: "));
        CHECK_THAT(section, ContainsSubstring("Entries marked (global) are read-only in this "
                                              "session, and nothing new can be saved for every "
                                              "project.\n"));
        CHECK(section.find("This project's entries") == std::string::npos);
    }
    SECTION("project only: no global entry, fact or skill") {
        const auto section = Section(f, Rules("off", "read_write"));
        CHECK_THAT(section, ContainsSubstring("- proj-fact: proj-fact line"));
        CHECK_THAT(section, ContainsSubstring("proj-skill"));
        CHECK(section.find("user-pref") == std::string::npos);
        CHECK(section.find("user-skill") == std::string::npos);
        CHECK(section.find("(global)") == std::string::npos);
        CHECK_THAT(section, ContainsSubstring("Nothing can be saved for every project in this "
                                              "session.\n"));
    }
    SECTION("read-only everything: entries and memory_read, no saving") {
        const auto section = Section(f, Rules("read", "read"));
        CHECK_THAT(section, ContainsSubstring("read the full text with memory_read"));
        CHECK_THAT(section, ContainsSubstring("- user-pref (global)"));
        CHECK(section.find("Budget") == std::string::npos);
        CHECK(section.find("memory_save") == std::string::npos);
        // Nothing is writable at all: memory_save is not offered, and the
        // section says nothing of saving.
        CHECK(section.find("read-only") == std::string::npos);
        CHECK(section.find("can be saved") == std::string::npos);
    }
    SECTION("read-only project: its entries said read-only, saves go global") {
        const auto section = Section(f, Rules("read_write", "read"));
        CHECK_THAT(section, ContainsSubstring("This project's entries (those not marked "
                                              "(global)) are read-only in this session"));
        CHECK(section.find("Entries marked (global) are read-only") == std::string::npos);
    }
    SECTION("all off: no section") {
        CHECK(Section(f, Rules("off", "off")).empty());
        // Nor the untrusted notice: the project's memory is none of this
        // preset's either way.
        f.trust.trusted = false;
        CHECK(Section(f, Rules("off", "off")).empty());
    }
    SECTION("untrusted project with global off: no memory, said plainly") {
        f.trust.trusted = false;
        const auto rules = Rules("off", "read_write");
        const auto section = Section(f, rules);
        CHECK(section ==
              "No saved memory is available in this session: this project is not trusted, so "
              "its 1 saved fact is not loaded and nothing can be saved to it. The user can run "
              "/trust-directory to change that.\n");
        // A preset with no memory tool hears nothing of it.
        CHECK(RenderMemorySection(*f.rt, f.session_root, OfferedFrom({}), 0, rules).empty());
    }
    SECTION("no project bound with global off: no memory, said plainly") {
        const auto rules = Rules("off", "read_write");
        const auto section =
            RenderMemorySection(*f.rt, fs::path(), OfferedUnder(rules), 0, rules);
        CHECK(section == "No saved memory is available in this session: it has no project to "
                         "keep entries in.\n");
        CheckNamesNoConfig(section);
    }
    SECTION("untrusted read-only project with global off: no word of saving") {
        f.trust.trusted = false;
        const auto section = Section(f, Rules("off", "read"));
        CHECK(section ==
              "No saved memory is available in this session: this project is not trusted, so "
              "its 1 saved fact is not loaded. The user can run /trust-directory to change "
              "that.\n");
    }
    SECTION("the contributor reads the scopes from the session's preset") {
        auto contributor = MakeMemorySectionContributor(f.rt);
        minimal::agent::ContextRequest request;
        request.project_root = f.session_root;
        request.tool_keys = {"memory_read", "memory_save", "skill"};
        const json options = Slice("off", "read_write");
        const auto state = Fixture::Bind(&options);
        request.preset_state = state.get();
        const auto section = contributor->Contribute(request);
        REQUIRE(section.has_value());
        CHECK(section->body.find("user-pref") == std::string::npos);
        CHECK_THAT(section->body, ContainsSubstring("proj-fact"));
        request.preset_state = nullptr;  // no preset options: the default
        CHECK_THAT(contributor->Contribute(request)->body, ContainsSubstring("user-pref"));
    }
}

TEST_CASE("a learned skill in a scope the preset does not read is not seen",
          "[memory][memory_scopes]") {
    Fixture f;
    const auto visibility = MakeLearnedVisibility(f.rt);
    const fs::path global_skill = f.rt->config_dir / "skills" / "user-skill" / "SKILL.md";
    const fs::path project_skill = f.project / ".minimal" / "skills" / "proj-skill" / "SKILL.md";
    REQUIRE(fs::exists(global_skill));
    REQUIRE(fs::exists(project_skill));

    // Memory reads its own state in the preset's states, and no other's.
    const auto bound = [](const std::string& global, const std::string& project) {
        const json slice = Slice(global, project);
        return Fixture::Bind(&slice);
    };
    const minimal::config::PresetStates none;
    CHECK(visibility->Sees(none, global_skill));
    CHECK(visibility->Sees(none, project_skill));
    minimal::config::PresetStates no_global;
    no_global["memory"] = bound("off", "read");
    no_global["other"] = bound("read", "off");
    CHECK_FALSE(visibility->Sees(no_global, global_skill));
    CHECK(visibility->Sees(no_global, project_skill));
    minimal::config::PresetStates no_project;
    no_project["memory"] = bound("read", "off");
    CHECK(visibility->Sees(no_project, global_skill));
    CHECK_FALSE(visibility->Sees(no_project, project_skill));

    // Whether any learned skill is seen: some scope of its own is read.
    CHECK(visibility->SeesAny(none));
    CHECK(visibility->SeesAny(no_global));
    CHECK(visibility->SeesAny(no_project));
    minimal::config::PresetStates neither;
    neither["memory"] = bound("off", "off");
    neither["other"] = bound("read", "read");
    CHECK_FALSE(visibility->SeesAny(neither));
}

namespace {

// The preset registry with the memory and skills plugins' preset seams, the
// way the server wires them: memory's definition builders, and the skill
// tool's listing asking memory's visibility through the services.
struct PresetHarness {
    minimal::testing::TempDir tempdir;
    fs::path dir = tempdir.path();
    minimal::tools::PermissionModelRegistry models;
    minimal::agent::PresetExtensionRegistry extensions;
    minimal::plugins::ServiceRegistry services;
    std::shared_ptr<MemoryRuntime> rt = std::make_shared<MemoryRuntime>();
    std::shared_ptr<minimal::skills::LearnedVisibility> visibility;
    std::unique_ptr<minimal::skills::SkillRegistry> skills;
    std::unique_ptr<minimal::agent::AgentPresetRegistry> registry;
    // A trusted project with a learned skill of its own.
    fs::path project = dir / "proj";
    FakeTrust trust;

    PresetHarness() {
        Write("providers.json",
              R"({"providers":{"p":{"backend":"openai","url":"http://x/v1","models":{"m":{}}}}})");
        Write("settings.json", R"({"default_agent_preset":"build","default_model":"p/m"})");
        Write("skills/curated/SKILL.md", "---\nname: curated\ndescription: Hand-written.\n---\nC.\n");
        Write("skills/saved/SKILL.md",
              "---\nname: saved\ndescription: Saved by memory.\nlearned: true\n---\nS.\n");
        Write("proj/.git/HEAD", "ref: refs/heads/main\n");
        Write("proj/.minimal/skills/mine/SKILL.md",
              "---\nname: mine\ndescription: Saved here.\nlearned: true\n---\nM.\n");
        rt->live = std::make_shared<minimal::common::LiveValue<MemorySettings>>(MemorySettings{});
        rt->config_dir = dir;
        rt->trust = &trust;
    }

    void Write(const fs::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    // Lists the curated skill; learned skills pass by the skills plugin's
    // default (`@learned: allow`), so only memory's scopes decide them.
    // `skills`: the preset's skills entry instead.
    void Preset(const std::string& name, const std::string& extra,
                const std::string& skills = "{permissions: [curated]}") {
        std::string text = "---\nname: " + name + "\nmodel: p/m\nplugins:\n  skills: ";
        text += skills;
        text += "\n";
        text += extra;
        text += "---\nYou are ";
        text += name;
        text += ".\n";
        Write("agents/" + name + ".md", text);
    }

    void Build() {
        skills = std::make_unique<minimal::skills::SkillRegistry>(
            minimal::skills::SkillRegistry::Load(dir));
        skills->SetProjectTrust(&trust);
        models.SetAttribution("skills");
        models.Register(minimal::skills::MakeSkillsPermissionModel(skills.get(), &services));
        models.ClearAttribution();
        visibility = MakeLearnedVisibility(rt);
        services.Provide(std::string(minimal::skills::kLearnedVisibilityServiceName),
                         static_cast<minimal::skills::LearnedVisibility*>(visibility.get()));
        extensions.SetAttribution("skills");
        extensions.AddDefinitionBuilder(minimal::skills::kSkillToolName,
                                        minimal::skills::MakeSkillDefinitionBuilder(*skills,
                                                                                    &services));
        extensions.AddPromptAppendix(minimal::skills::MakePreloadAppendix(*skills, &services));
        extensions.ClearAttribution();
        extensions.SetAttribution("memory");
        extensions.SetStateBinder(MakeScopesBinder());
        extensions.AddDefinitionBuilder(kMemorySaveToolName,
                                        MakeScopedDefinitionBuilder(&MemorySaveDefinition));
        extensions.AddDefinitionBuilder(kMemoryReadToolName,
                                        MakeScopedDefinitionBuilder(&MemoryReadDefinition));
        extensions.AddDefinitionBuilder(kMemoryForgetToolName,
                                        MakeScopedDefinitionBuilder(&MemoryForgetDefinition));
        extensions.ClearAttribution();
        registry = std::make_unique<minimal::agent::AgentPresetRegistry>(
            dir, minimal::config::LoadSettingsConfig(dir / "settings.json"));
        registry->SetPermissionModels(&models);
        registry->SetExtensions(&extensions);
    }

    static const minimal::llm::ToolDefinition& Def(const minimal::agent::AgentPreset& preset,
                                                   const std::string& tool) {
        return preset.tool_definition_overrides.at(tool);
    }
};

}  // namespace

TEST_CASE("a preset's memory scopes reach its tool definitions and its skill listing",
          "[memory][memory_scopes]") {
    PresetHarness h;
    h.Preset("build", "");
    h.Preset("project-only", "  memory: {options: {scopes: {global: off}}}\n");
    h.Preset("readers", "  memory: {options: {scopes: {global: read, project: read}}}\n");
    h.Preset("typo", "  memory: {options: {scopes: {global: write}}}\n");
    h.Build();

    const auto build = h.registry->Resolve("build");
    CHECK(ScopeEnum(PresetHarness::Def(build, "memory_save")) == json({"project", "global"}));
    CHECK_THAT(PresetHarness::Def(build, "skill").description, ContainsSubstring("- saved:"));

    // global: off hides the global learned skill from the listing too; a
    // curated skill is none of memory's business.
    const auto project_only = h.registry->Resolve("project-only");
    CHECK(ScopeEnum(PresetHarness::Def(project_only, "memory_read")) == json({"project"}));
    const auto listing = PresetHarness::Def(project_only, "skill").description;
    CHECK(listing.find("- saved:") == std::string::npos);
    CHECK_THAT(listing, ContainsSubstring("- curated:"));

    const auto readers = h.registry->Resolve("readers");
    CHECK(PresetHarness::Def(readers, "memory_save").name.empty());    // withheld
    CHECK(PresetHarness::Def(readers, "memory_forget").name.empty());  // withheld
    CHECK(PresetHarness::Def(readers, "memory_read").name == "memory_read");
    CHECK_THAT(PresetHarness::Def(readers, "skill").description, ContainsSubstring("- saved:"));

    // A malformed slice: the preset does not resolve, and the error names it.
    CHECK_THROWS_WITH(h.registry->Resolve("typo"),
                      ContainsSubstring("agent preset 'typo'") &&
                          ContainsSubstring("plugins: memory: options.scopes.global must be off, read "
                                            "or read_write"));
}

TEST_CASE("the skill tool refuses a learned skill in a scope the preset does not read",
          "[memory][memory_scopes][skills]") {
    // Named directly -- not from the listing, which leaves it out -- it is no
    // skill of the session's: the gate judges it as a name nothing has and
    // the tool answers "unknown skill", as for one. A curated skill and a
    // learned one in a scope the preset reads load as before.
    PresetHarness h;
    h.Preset("no-global", "  memory: {options: {scopes: {global: off}}}\n");
    h.Preset("no-project", "  memory: {options: {scopes: {project: off}}}\n");
    h.Build();
    minimal::skills::SkillTool tool(*h.skills, &h.services);
    const auto model = minimal::skills::MakeSkillsPermissionModel(h.skills.get(), &h.services);

    struct Case {
        const char* preset;
        const char* unseen;  // a learned skill in the scope the preset turns off
        const char* seen;    // the other scope's
    };
    for (const Case& c : {Case{"no-global", "saved", "mine"}, Case{"no-project", "mine", "saved"}}) {
        INFO(c.preset);
        const auto preset = h.registry->Resolve(c.preset, h.project);
        minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = h.project;
        ctx.preset_states = &preset.plugin_states;
        const auto* layer = minimal::skills::FindSkillsLayer(preset.permission_models);
        REQUIRE(layer != nullptr);
        const auto gate = [&](const std::string& name) {
            const json input{{"name", name}};
            return model->Resolve(
                minimal::tools::PermissionQuery{tool, "skill", input, ctx, layer});
        };

        const auto unseen = gate(c.unseen);
        const auto nothing = gate("no-such-skill");
        CHECK(unseen.mode == nothing.mode);
        CHECK(unseen.mode == minimal::tools::PermissionMode::AlwaysDeny);
        const auto refused = tool.execute(json{{"name", c.unseen}}, ctx);
        CHECK(refused.is_error);
        CHECK(refused.content_text == std::string("unknown skill: ") + c.unseen);

        CHECK(gate(c.seen).mode == minimal::tools::PermissionMode::AlwaysAllow);
        const auto loaded = tool.execute(json{{"name", c.seen}}, ctx);
        CHECK_FALSE(loaded.is_error);
        CHECK(gate("curated").mode == minimal::tools::PermissionMode::AlwaysAllow);
    }

    // With no preset states handed over (no memory scopes), both load.
    minimal::tools::ToolContext plain{minimal::common::DefaultLogger()};
    plain.project_root = h.project;
    CHECK_FALSE(tool.execute(json{{"name", "saved"}}, plain).is_error);
    CHECK_FALSE(tool.execute(json{{"name", "mine"}}, plain).is_error);
}

namespace {

// Every string a session on `preset` is shown before it calls anything: the
// system prompt (preloaded skills included) and each tool's description and
// schema.
std::string ModelVisible(const minimal::agent::AgentPreset& preset) {
    std::string out = preset.system_prompt;
    for (const auto& [name, def] : preset.tool_definition_overrides) {
        out += '\n';
        out += def.description;
        out += '\n';
        out += def.input_schema.dump();
    }
    return out;
}

}  // namespace

TEST_CASE("a skill in a scope the preset does not read leaves no trace the model sees",
          "[memory][memory_scopes][skills]") {
    // A learned skill there, and one there that fails to load -- its
    // frontmatter cannot say it is not learned -- are in no listing, no
    // preload, no Memory section and no answer: naming one gets the answer
    // a name no skill has gets, never its load error.
    PresetHarness h;
    h.Write("skills/secret-recipe/SKILL.md",
            "---\nname: secret-recipe\ndescription: Hidden.\nlearned: true\n---\nGLOBAL SECRET.\n");
    h.Write("skills/secret-broken/SKILL.md",
            "---\nname: secret-broken\nlearned: true\n---\nGLOBAL SECRET.\n");  // no description
    h.Write("proj/.minimal/skills/proj-secret/SKILL.md",
            "---\nname: proj-secret\ndescription: Hidden.\nlearned: true\n---\nPROJECT SECRET.\n");
    h.Write("proj/.minimal/skills/proj-broken/SKILL.md",
            "---\nname: proj-broken\nlearned: true\n---\nPROJECT SECRET.\n");
    // Where memory never writes: a shipped skill is not learned, so its load
    // error is the operator's to see whatever the scopes.
    h.Write("proj/.claude/skills/shipped-broken/SKILL.md", "---\nname: shipped-broken\n---\nB.\n");
    // Learned skills ruled apart from every other name (`*`), so a hidden
    // one answered as learned would not pass for an unknown name.
    const std::string no_global = "  memory: {options: {scopes: {global: off}}}\n";
    const std::string no_project = "  memory: {options: {scopes: {project: off}}}\n";
    h.Preset("no-global", no_global, "{permissions: {\"*\": deny}}");
    h.Preset("no-global-preload", no_global,
             "{permissions: {\"*\": allow, \"@learned\": preload}}");
    h.Preset("no-project", no_project, "{permissions: {\"*\": deny}}");
    h.Preset("no-project-preload", no_project,
             "{permissions: {\"*\": allow, \"@learned\": preload}}");
    h.Build();
    minimal::skills::SkillTool tool(*h.skills, &h.services);
    const auto model = minimal::skills::MakeSkillsPermissionModel(h.skills.get(), &h.services);

    struct Case {
        const char* preset;
        ScopeRules rules;
        std::vector<std::string> unseen;  // learned (or maybe learned) in the scope turned off
        const char* seen;                 // the other scope's learned skill
        const char* seen_shown;           // ...as the preset is shown it
        const char* hidden_body;          // what the unseen skills' files hold
    };
    const std::vector<std::string> global_names{"secret-recipe", "secret-broken"};
    const std::vector<std::string> project_names{"proj-secret", "proj-broken"};
    for (const Case& c :
         {Case{"no-global", Rules("off", "read_write"), global_names, "mine", "- mine:",
               "GLOBAL SECRET"},
          Case{"no-global-preload", Rules("off", "read_write"), global_names, "mine",
               "Preloaded skill: mine", "GLOBAL SECRET"},
          Case{"no-project", Rules("read_write", "off"), project_names, "saved", "- saved:",
               "PROJECT SECRET"},
          Case{"no-project-preload", Rules("read_write", "off"), project_names, "saved",
               "Preloaded skill: saved", "PROJECT SECRET"}}) {
        INFO(c.preset);
        const auto preset = h.registry->Resolve(c.preset, h.project);
        std::string shown = ModelVisible(preset);
        shown += RenderMemorySection(*h.rt, h.project, OfferedUnder(c.rules), 0, c.rules);
        CHECK_THAT(shown, ContainsSubstring(c.seen_shown));
        for (const auto& name : c.unseen) {
            INFO(name);
            CHECK(shown.find(name) == std::string::npos);
        }
        CHECK(shown.find(c.hidden_body) == std::string::npos);

        minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = h.project;
        ctx.preset_states = &preset.plugin_states;
        const auto* layer = minimal::skills::FindSkillsLayer(preset.permission_models);
        REQUIRE(layer != nullptr);
        const auto gate = [&](const std::string& name) {
            const json input{{"name", name}};
            return model->Resolve(
                minimal::tools::PermissionQuery{tool, "skill", input, ctx, layer});
        };
        // The answers for a name nothing has, with that name put in.
        const auto nothing = gate("no-such-skill");
        const auto nothing_result = tool.execute(json{{"name", "no-such-skill"}}, ctx);
        const auto with_name = [](std::string text, const std::string& name) {
            for (auto at = text.find("no-such-skill"); at != std::string::npos;
                 at = text.find("no-such-skill", at + name.size())) {
                text.replace(at, std::string("no-such-skill").size(), name);
            }
            return text;
        };
        // A learned skill the preset sees is answered otherwise: the checks
        // below can tell the two apart.
        CHECK(gate(c.seen).mode != nothing.mode);
        for (const auto& name : c.unseen) {
            INFO(name);
            const auto answer = gate(name);
            CHECK(answer.mode == nothing.mode);
            CHECK(answer.model_why == with_name(nothing.model_why, name));
            const auto result = tool.execute(json{{"name", name}}, ctx);
            CHECK(result.is_error == nothing_result.is_error);
            CHECK(result.content_text == with_name(nothing_result.content_text, name));
            CHECK(result.content_text.find("not loaded") == std::string::npos);
            CHECK(result.content_text.find("description") == std::string::npos);
        }
    }

    // A broken skill the preset does see still says why it does not load:
    // the shipped one under either preset, and the learned roots' own with
    // no memory scopes at all.
    const auto no_project_preset = h.registry->Resolve("no-project", h.project);
    minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
    ctx.project_root = h.project;
    ctx.preset_states = &no_project_preset.plugin_states;
    CHECK_THAT(tool.execute(json{{"name", "shipped-broken"}}, ctx).content_text,
               ContainsSubstring("skill 'shipped-broken' is not loaded: "));
    minimal::tools::ToolContext plain{minimal::common::DefaultLogger()};
    plain.project_root = h.project;
    for (const char* name : {"secret-broken", "proj-broken"}) {
        INFO(name);
        CHECK_THAT(tool.execute(json{{"name", name}}, plain).content_text,
                   ContainsSubstring("is not loaded: "));
    }
}

TEST_CASE("a hidden skill shadows nothing: the next declaration of its name stands",
          "[memory][memory_scopes][skills]") {
    // A project learned skill and a global one of the same name (saved by a
    // preset that does not read the project's, or by hand). Where the
    // project's is hidden, the global one is the preset's -- listed,
    // preloaded and loaded -- as if the project's were not there. Likewise a
    // skill the project ships farther along the walk.
    PresetHarness h;
    h.Write("skills/dup/SKILL.md",
            "---\nname: dup\ndescription: The global one.\nlearned: true\n---\nGLOBAL DUP.\n");
    h.Write("proj/.minimal/skills/dup/SKILL.md",
            "---\nname: dup\ndescription: The project one.\nlearned: true\n---\nPROJECT DUP.\n");
    h.Write("proj/.minimal/skills/shipped/SKILL.md",
            "---\nname: shipped\ndescription: Hidden.\nlearned: true\n---\nPROJECT DUP.\n");
    h.Write("proj/.claude/skills/shipped/SKILL.md",
            "---\nname: shipped\ndescription: Shipped.\n---\nSHIPPED BODY.\n");
    const std::string no_project = "  memory: {options: {scopes: {project: off}}}\n";
    h.Preset("no-project", no_project, "{permissions: {\"*\": allow}}");
    h.Preset("no-project-preload", no_project, "{permissions: {\"*\": preload, \"@learned\": preload}}");
    h.Preset("build", "", "{permissions: {\"*\": allow}}");
    h.Build();
    minimal::skills::SkillTool tool(*h.skills, &h.services);

    const auto preset = h.registry->Resolve("no-project", h.project);
    const std::string listing = PresetHarness::Def(preset, "skill").description;
    CHECK_THAT(listing, ContainsSubstring("- dup: The global one."));
    CHECK_THAT(listing, ContainsSubstring("- shipped: Shipped."));
    CHECK(listing.find("The project one") == std::string::npos);
    CHECK(listing.find("Hidden") == std::string::npos);
    minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
    ctx.project_root = h.project;
    ctx.preset_states = &preset.plugin_states;
    const auto dup = tool.execute(json{{"name", "dup"}}, ctx);
    REQUIRE_FALSE(dup.is_error);
    CHECK_THAT(dup.content_text, ContainsSubstring("GLOBAL DUP."));
    CHECK(dup.content_text.find("PROJECT DUP") == std::string::npos);
    const auto shipped = tool.execute(json{{"name", "shipped"}}, ctx);
    REQUIRE_FALSE(shipped.is_error);
    CHECK_THAT(shipped.content_text, ContainsSubstring("SHIPPED BODY."));

    const auto preloaded = h.registry->Resolve("no-project-preload", h.project).system_prompt;
    CHECK_THAT(preloaded, ContainsSubstring("GLOBAL DUP."));
    CHECK_THAT(preloaded, ContainsSubstring("SHIPPED BODY."));
    CHECK(preloaded.find("PROJECT DUP") == std::string::npos);

    // A preset that reads both sees the nearest, as before.
    const auto build = h.registry->Resolve("build", h.project);
    CHECK_THAT(PresetHarness::Def(build, "skill").description,
               ContainsSubstring("- dup: The project one."));
    minimal::tools::ToolContext both{minimal::common::DefaultLogger()};
    both.project_root = h.project;
    both.preset_states = &build.plugin_states;
    CHECK_THAT(tool.execute(json{{"name", "dup"}}, both).content_text,
               ContainsSubstring("PROJECT DUP."));
}

TEST_CASE("the skill tool speaks of saved skills only where the preset sees learned ones",
          "[memory][memory_scopes][skills]") {
    // With both scopes off, no learned skill -- saved before, during or by
    // another session -- is the session's: the name field offers none, and
    // a preset that lists nothing gets no skill tool. It says so in no
    // words of config.
    PresetHarness h;
    h.Preset("build", "");
    h.Preset("memory-off", "  memory: {options: {scopes: {global: off, project: off}}}\n");
    h.Preset("memory-off-unlisted", "  memory: {options: {scopes: {global: off, project: off}}}\n",
             "{permissions: []}");
    h.Preset("readers", "  memory: {options: {scopes: {global: read, project: read}}}\n");
    h.Build();
    const auto name_doc = [&](const std::string& preset) {
        return PresetHarness::Def(h.registry->Resolve(preset, h.project), "skill")
            .input_schema["properties"]["name"]["description"]
            .get<std::string>();
    };
    CHECK_THAT(name_doc("build"), ContainsSubstring("saved during this session"));
    // Read-only: another session's save is still the session's to load.
    CHECK_THAT(name_doc("readers"), ContainsSubstring("saved during this session"));

    const auto off = h.registry->Resolve("memory-off", h.project);
    const minimal::llm::ToolDefinition def = PresetHarness::Def(off, "skill");
    CHECK(def.name == "skill");
    std::string shown = def.description;
    shown += def.input_schema.dump();
    CHECK(shown.find("saved") == std::string::npos);
    CHECK(shown.find("learned") == std::string::npos);
    CheckNamesNoConfig(shown);
    CHECK_THAT(def.description, ContainsSubstring("- curated:"));

    CHECK(PresetHarness::Def(h.registry->Resolve("memory-off-unlisted", h.project), "skill")
              .name.empty());
}

namespace {

// Fixture's memory runtime, with the skills plugin's name lookup and
// memory's visibility wired as the server wires them.
struct SaveHarness {
    Fixture f;
    std::unique_ptr<minimal::skills::SkillRegistry> skills;
    std::shared_ptr<minimal::skills::LearnedVisibility> visibility;
    std::unique_ptr<minimal::skills::SeenSkillNames> names;
    minimal::plugins::ServiceRegistry services;

    // `config_in_project`: the config directory is the project's own
    // .minimal, so both scopes' directories are one.
    explicit SaveHarness(bool config_in_project = false) {
        if (config_in_project) f.rt->config_dir = f.project / ".minimal";
        skills = std::make_unique<minimal::skills::SkillRegistry>(
            minimal::skills::SkillRegistry::Load(f.rt->config_dir));
        skills->SetProjectTrust(&f.trust);
        visibility = MakeLearnedVisibility(f.rt);
        names = std::make_unique<minimal::skills::SeenSkillNames>(*skills, &services);
        services.Provide(std::string(minimal::skills::kLearnedVisibilityServiceName),
                         static_cast<minimal::skills::LearnedVisibility*>(visibility.get()));
        services.Provide(std::string(minimal::skills::kSkillNamesServiceName),
                         static_cast<minimal::skills::SkillNames*>(names.get()));
        f.rt->services = &services;
    }

    // A save as a session on a preset with these scopes makes it: its
    // state, and the preset's whole states for the skills plugin.
    minimal::tools::ToolResult Save(const json& input, const json& slice) {
        return Call(*MakeMemorySaveTool(f.rt), input, slice);
    }
    minimal::tools::ToolResult Forget(const json& input, const json& slice) {
        return Call(*MakeMemoryForgetTool(f.rt), input, slice);
    }
    minimal::tools::ToolResult Call(minimal::tools::Tool& tool, const json& input,
                                    const json& slice) {
        const minimal::config::PresetState state = Fixture::Bind(&slice);
        minimal::config::PresetStates states;
        states["memory"] = state;
        minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = f.session_root;
        ctx.preset_state = state.get();
        ctx.preset_states = &states;
        return tool.execute(input, ctx);
    }
};

void WriteText(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

std::string ReadAll(const fs::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("memory_save's name check counts only what the preset sees",
          "[memory][memory_scopes][skills]") {
    SaveHarness h;
    const json no_global = Slice("off", "read_write");
    // The global learned skill is none of this preset's: its name is free
    // in the project, and the answer says nothing of it.
    const auto saved = h.Save(Fixture::Entry("user-skill", "skill", "project"), no_global);
    REQUIRE_FALSE(saved.is_error);
    CHECK(saved.content_text.find("global") == std::string::npos);
    CHECK(fs::exists(h.f.project / ".minimal" / "skills" / "user-skill" / "SKILL.md"));
    CHECK_THAT(ReadAll(h.f.rt->config_dir / "skills" / "user-skill" / "SKILL.md"),
               ContainsSubstring("user-skill line"));

    // A curated global skill is the preset's whatever its memory scopes: a
    // learned one of that name would shadow it, so the name is taken.
    WriteText(h.f.rt->config_dir / "skills" / "curated-g" / "SKILL.md",
              "---\ndescription: hand-written.\n---\nBody.\n");
    const auto clash = h.Save(Fixture::Entry("curated-g", "skill", "project"), no_global);
    REQUIRE(clash.is_error);
    CHECK_THAT(clash.content_text, ContainsSubstring("already exists"));

    // The other way round: the project's learned skill is hidden, and its
    // name is free for a global one.
    const auto global = h.Save(Fixture::Entry("proj-skill", "skill", "global"),
                               Slice("read_write", "off"));
    REQUIRE_FALSE(global.is_error);
    CHECK(global.content_text.find("project") == std::string::npos);
    CHECK(fs::exists(h.f.rt->config_dir / "skills" / "proj-skill" / "SKILL.md"));

    // A save by a preset that reads both scopes is refused as before: the
    // other scope's entry is in its memory.
    const auto both = h.Save(Fixture::Entry("proj-fact", "fact", "global"),
                             Slice("read_write", "read_write"));
    REQUIRE(both.is_error);
    CHECK_THAT(both.content_text, ContainsSubstring("taken by a fact (project)"));
}

TEST_CASE("memory_save and memory_forget leave another scope's file alone when it is the same file",
          "[memory][memory_scopes]") {
    // The config directory inside the project: the global and the project
    // directories are one, and each file is both scopes' at once.
    SaveHarness h(/*config_in_project=*/true);
    const fs::path fact = h.f.project / ".minimal" / "memory" / "proj-fact.md";
    const fs::path skill = h.f.project / ".minimal" / "skills" / "proj-skill" / "SKILL.md";
    const std::string fact_before = ReadAll(fact);
    const std::string skill_before = ReadAll(skill);
    REQUIRE_FALSE(fact_before.empty());
    REQUIRE_FALSE(skill_before.empty());

    struct Case {
        const char* global;
        const char* project;
        const char* scope;  // the one written
    };
    for (const Case& c : {Case{"off", "read_write", "project"}, Case{"read_write", "off", "global"},
                          Case{"read", "read_write", "project"}}) {
        INFO(c.global << " " << c.project);
        const json slice = Slice(c.global, c.project);
        json input = Fixture::Entry("proj-fact", "fact", c.scope);
        input["body"] = "Overwritten.";
        const auto fact_refused = h.Save(input, slice);
        REQUIRE(fact_refused.is_error);
        input = Fixture::Entry("proj-skill", "skill", c.scope);
        input["body"] = "Overwritten.";
        const auto skill_refused = h.Save(input, slice);
        REQUIRE(skill_refused.is_error);
        // Where the other scope is off, the refusal names neither it nor
        // its file.
        if (std::string(c.global) == "off" || std::string(c.project) == "off") {
            CHECK(fact_refused.content_text ==
                  "a fact named proj-fact already exists and was not saved to memory: choose "
                  "another name");
            CHECK(skill_refused.content_text ==
                  "a skill named proj-skill already exists and was not saved to memory: choose "
                  "another name");
        }
        // Nor is either forgotten through the other scope.
        const auto forget_fact = h.Forget(Fixture::Named("proj-fact", "fact", c.scope), slice);
        REQUIRE(forget_fact.is_error);
        CHECK(forget_fact.content_text == "the fact proj-fact cannot be forgotten in this session");
        CHECK(h.Forget(Fixture::Named("proj-skill", "skill", c.scope), slice).is_error);
        CHECK(ReadAll(fact) == fact_before);
        CHECK(ReadAll(skill) == skill_before);
    }

    // A hand-made file whose name holds a control byte is listed, and
    // forgotten, by its folded name: still the other scope's file.
    const fs::path odd = h.f.project / ".minimal" / "memory" / "odd\x01name.md";
    WriteText(odd, "---\ndescription: odd.\n---\nBody.\n");
    const std::string folded = minimal::common::FoldControls("odd\x01name");
    REQUIRE(folded != "odd\x01name");
    CHECK(h.Forget(Fixture::Named(folded, "fact", "project"), Slice("off", "read_write")).is_error);
    CHECK(fs::exists(odd));

    // A new name is the target scope's to save.
    REQUIRE_FALSE(
        h.Save(Fixture::Entry("fresh-fact", "fact", "project"), Slice("off", "read_write")).is_error);
}

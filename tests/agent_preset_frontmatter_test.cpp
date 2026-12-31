#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <fstream>
#include <string>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "temp_dir.hpp"

using namespace minimal;
using namespace minimal::agent;
using json = nlohmann::json;

namespace {

AgentPresetFrontmatter Parse(const std::string& markdown) {
    return ParseAgentPresetFrontmatter(config::parse_frontmatter_markdown(markdown));
}

}  // namespace

TEST_CASE("ParseAgentPresetFrontmatter: minimal valid preset", "[agent_preset_frontmatter]") {
    auto preset = Parse(
        "---\n"
        "name: build\n"
        "---\n"
        "You are a build agent.\n");

    CHECK(preset.name == "build");
    CHECK(preset.description.empty());
    CHECK(preset.model.empty());
    CHECK(preset.tools.empty());
    CHECK(preset.plugins.empty());
    CHECK(preset.tool_slices == json::object());
    CHECK(preset.plugin_slices == json::object());
    CHECK(preset.tool_sources.empty());
    CHECK(preset.compression_prompt.empty());
    CHECK(preset.body == "You are a build agent.\n");
}

TEST_CASE("ParseAgentPresetFrontmatter: missing name throws", "[agent_preset_frontmatter]") {
    CHECK_THROWS_AS(Parse("---\ndescription: no name here\n---\nbody\n"), std::runtime_error);
}

TEST_CASE("ParseAgentPresetFrontmatter: no model is legal and means the default",
          "[agent_preset_frontmatter]") {
    // `provider` used to be required here. It no longer exists: a preset names
    // one model as <provider>/<model>, and omitting it defers to
    // settings.default_model -- which this layer cannot see, by design.
    auto preset = Parse("---\nname: build\n---\nbody\n");
    CHECK(preset.model.empty());
}

TEST_CASE("ParseAgentPresetFrontmatter: a malformed model ref throws here, not at the first turn",
          "[agent_preset_frontmatter]") {
    // Shape is decidable without a cross-file lookup, and catching it at load
    // names the preset. `qwen4` alone is the mistake someone carrying an old
    // preset forward will actually make.
    CHECK_THROWS_AS(Parse("---\nname: build\nmodel: qwen4\n---\nbody\n"), std::runtime_error);
    CHECK_THROWS_AS(Parse("---\nname: build\nmodel: local/\n---\nbody\n"), std::runtime_error);
    CHECK_THROWS_AS(Parse("---\nname: build\nmodel: /qwen4\n---\nbody\n"), std::runtime_error);
}

TEST_CASE("ParseAgentPresetFrontmatter: a discovered model id may itself contain a slash",
          "[agent_preset_frontmatter]") {
    // A preset naming an OpenRouter-shaped model under provider "openrouter"
    // must not be rejected here just because it has two slashes -- the FIRST
    // slash is the provider boundary, same as --model/`/model`.
    auto preset = Parse("---\nname: build\nmodel: openrouter/anthropic/claude-opus-5\n---\nbody\n");
    CHECK(preset.model == "openrouter/anthropic/claude-opus-5");
}

TEST_CASE("ParseAgentPresetFrontmatter: tools and tool_sources lists decode", "[agent_preset_frontmatter]") {
    auto preset = Parse(
        "---\n"
        "name: build\n"
        "description: Builds things\n"
        "model: openai-main/gpt-4.1\n"
        "tools: [read, write, bash]\n"
        "tool_sources:\n"
        "  mcp: [search]\n"
        "---\n"
        "body\n");

    CHECK(preset.description == "Builds things");
    CHECK(preset.model == "openai-main/gpt-4.1");
    CHECK(preset.tools == std::vector<std::string>{"read", "write", "bash"});
    CHECK(preset.tool_sources.at("mcp") == std::vector<std::string>{"search"});
}

TEST_CASE("ParseAgentPresetFrontmatter: allowed_subagents is gone, with the migration named",
          "[agent_preset_frontmatter]") {
    // The allow-list is the subagents plugin's own slice now; a preset still
    // carrying the old key gets the fix, not a provider parameter.
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(
        Parse("---\nname: build\nallowed_subagents: [researcher]\n---\nbody\n"),
        ContainsSubstring("'allowed_subagents' was removed") &&
            ContainsSubstring("tool_config: {subagents: {allowed: [...]}}") &&
            ContainsSubstring("--migrate-config"));
}


// --- tools: / plugins: entries ------------------------------------------------------

TEST_CASE("ParseAgentPresetFrontmatter: an entry is a name or {name: permissions}",
          "[agent_preset_frontmatter][permissions]") {
    auto preset = Parse(
        "---\n"
        "name: build\n"
        "tools:\n"
        "  - read\n"
        "  - bash: {default: deny, allow: [\"git *\"]}\n"
        "plugins:\n"
        "  - tools-search\n"
        "  - tools-fs:\n"
        "      write: deny\n"
        "  - tools-web: ask\n"
        "  - skills: [review, \"@learned\"]\n"
        "---\n"
        "body\n");

    CHECK(preset.tools == std::vector<std::string>{"read", "bash"});
    CHECK(preset.plugins ==
          std::vector<std::string>{"tools-search", "tools-fs", "tools-web", "skills"});
    // Slices are carried verbatim -- the owning plugin's spec or model
    // validates them when the preset resolves, not this layer -- and only
    // for the entries that wrote one.
    CHECK(preset.tool_slices == json::parse(R"({"bash": {"default": "deny", "allow": ["git *"]}})"));
    CHECK(preset.plugin_slices == json::parse(R"({"tools-fs": {"write": "deny"},
                                                  "tools-web": "ask",
                                                  "skills": ["review", "@learned"]})"));
    // Structural: none of it rides to the provider.
    CHECK(preset.extra_parameters.empty());
}

TEST_CASE("ParseAgentPresetFrontmatter: \"*\" and repeated names in tools",
          "[agent_preset_frontmatter][permissions]") {
    CHECK(Parse("---\nname: a\ntools: [\"*\"]\n---\nb\n").tools ==
          std::vector<std::string>{"*"});
    // A name listed twice is one entry; a slice on one of them is kept.
    const auto preset = Parse("---\nname: a\ntools: [read, {read: deny}, read]\n---\nb\n");
    CHECK(preset.tools == std::vector<std::string>{"read"});
    CHECK(preset.tool_slices == json{{"read", "deny"}});
}

TEST_CASE("ParseAgentPresetFrontmatter: entry shape errors name the field",
          "[agent_preset_frontmatter][permissions]") {
    using Catch::Matchers::ContainsSubstring;
    // A single value where a list belongs is refused, not read as "no tools".
    CHECK_THROWS_WITH(Parse("---\nname: a\ntools: \"*\"\n---\nb\n"),
                      ContainsSubstring("field 'tools' must be a list"));
    CHECK_THROWS_WITH(Parse("---\nname: a\nplugins: {tools-fs: {write: deny}}\n---\nb\n"),
                      ContainsSubstring("field 'plugins' must be a list"));
    // A map entry names exactly one entry.
    CHECK_THROWS_WITH(Parse("---\nname: a\ntools:\n  - {read: allow, write: deny}\n---\nb\n"),
                      ContainsSubstring("each tools entry is a name or {name: permissions}"));
    CHECK_THROWS_WITH(Parse("---\nname: a\nplugins:\n  - [tools-fs]\n---\nb\n"),
                      ContainsSubstring("each plugins entry is a name or {name: permissions}"));
    CHECK_THROWS_WITH(Parse("---\nname: a\ntools: [\"\"]\n---\nb\n"),
                      ContainsSubstring("field 'tools' must contain non-empty names"));
    // Two slices for one entry: neither can silently win.
    CHECK_THROWS_WITH(
        Parse("---\nname: a\nplugins:\n  - tools-bash: ask\n  - tools-bash: deny\n---\nb\n"),
        ContainsSubstring("plugins lists 'tools-bash' twice with permissions"));
}

TEST_CASE("ParseAgentPresetFrontmatter: mode decodes and validates",
          "[agent_preset_frontmatter]") {
    CHECK(Parse("---\nname: a\nmode: subagent\n---\nb\n").mode == AgentMode::Subagent);
    CHECK(Parse("---\nname: a\nmode: primary\n---\nb\n").mode == AgentMode::Primary);
    CHECK(Parse("---\nname: a\n---\nb\n").mode == AgentMode::All);
    CHECK_THROWS_AS(Parse("---\nname: a\nmode: sideways\n---\nb\n"), std::runtime_error);
}

TEST_CASE("ParseAgentPresetFrontmatter: disable, hidden, color and steps decode",
          "[agent_preset_frontmatter]") {
    auto preset = Parse(
        "---\n"
        "name: a\n"
        "disable: false\n"
        "hidden: true\n"
        "color: \"#ff6b6b\"\n"
        "steps: 12\n"
        "---\n"
        "body\n");
    CHECK_FALSE(preset.disable);
    CHECK(preset.hidden);
    CHECK(preset.color == "#ff6b6b");
    REQUIRE(preset.steps.has_value());
    CHECK(*preset.steps == 12);

    CHECK_THROWS_AS(Parse("---\nname: a\nhidden: yes-please\n---\nb\n"), std::runtime_error);
    // A quoted "true" is a string, not the flag: named, never taken.
    CHECK_THROWS_AS(Parse("---\nname: a\nhidden: \"true\"\n---\nb\n"), std::runtime_error);
    CHECK_THROWS_AS(Parse("---\nname: a\ndisable: 'false'\n---\nb\n"), std::runtime_error);
    CHECK_THROWS_AS(Parse("---\nname: a\nsteps: -3\n---\nb\n"), std::runtime_error);
    // Digits alone can overflow: the refusal names the key.
    CHECK_THROWS_WITH(Parse("---\nname: a\nsteps: 99999999999\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("steps is out of range"));
}

TEST_CASE("ParseAgentPresetFrontmatter: a tool_sources member is a name",
          "[agent_preset_frontmatter]") {
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(Parse("---\nname: a\ntool_sources:\n  mcp: [{x: 1}]\n---\nb\n"),
                      ContainsSubstring("tool_sources.mcp: members must be tool names"));
    CHECK_THROWS_WITH(Parse("---\nname: a\ntool_sources:\n  mcp: ['']\n---\nb\n"),
                      ContainsSubstring("tool_sources.mcp: members must be tool names"));
}

TEST_CASE("ParseAgentPresetFrontmatter: provider parameters go under parameters:",
          "[agent_preset_frontmatter]") {
    auto preset = Parse(
        "---\n"
        "name: deep-thinker\n"
        "model: openai/gpt-5\n"
        "parameters:\n"
        "  seed: \"007\"\n"
        "  stop: no\n"
        "  temperature: 0.2\n"
        "---\n"
        "body\n");
    CHECK(preset.extra_parameters["temperature"] == 0.2);
    CHECK(preset.extra_parameters["seed"] == "007");  // quoted stays a string
    CHECK(preset.extra_parameters["stop"] == "no");   // YAML 1.1 "no" is not a bool

    using Catch::Matchers::ContainsSubstring;
    // The top-level spellings opencode used are removed: the error names
    // where the parameter goes and the migration that moves it.
    for (const char* key : {"temperature", "top_p", "reasoningEffort"}) {
        CAPTURE(key);
        CHECK_THROWS_WITH(Parse(std::string("---\nname: a\n") + key + ": 1\n---\nb\n"),
                          ContainsSubstring(std::string("'") + key + "' was removed") &&
                              ContainsSubstring(std::string("parameters: {") + key) &&
                              ContainsSubstring("--migrate-config"));
    }
    // A typo'd structural key no longer rides to the provider.
    CHECK_THROWS_WITH(Parse("---\nname: a\nallowed-tools: [read]\n---\nb\n"),
                      ContainsSubstring("unknown field 'allowed-tools'"));
    CHECK_THROWS_WITH(Parse("---\nname: a\nparameters:\n  stream: true\n---\nb\n"),
                      ContainsSubstring("parameters.stream is a request field the harness owns"));
}

// --- tool_config -----------------------------------------------------------------

TEST_CASE("ParseAgentPresetFrontmatter: tool_config is a structural namespace map",
          "[agent_preset_frontmatter][tool_config]") {
    auto preset = Parse(
        "---\n"
        "name: a\n"
        "tool_config:\n"
        "  python:\n"
        "    venv: .venv\n"
        "    packages: [impacket, pefile]\n"
        "  other-plugin:\n"
        "    nested:\n"
        "      deep: true\n"
        "---\n"
        "body\n");
    REQUIRE(preset.tool_config.contains("python"));
    CHECK(preset.tool_config["python"]["venv"] == ".venv");
    REQUIRE(preset.tool_config["python"]["packages"].is_array());
    CHECK(preset.tool_config["python"]["packages"][0] == "impacket");
    CHECK(preset.tool_config["other-plugin"]["nested"]["deep"] == true);
}

TEST_CASE("ParseAgentPresetFrontmatter: absent tool_config is an empty object",
          "[agent_preset_frontmatter][tool_config]") {
    auto preset = Parse("---\nname: a\n---\nbody\n");
    CHECK(preset.tool_config.is_object());
    CHECK(preset.tool_config.empty());
}

TEST_CASE("ParseAgentPresetFrontmatter: tool_config never leaks into extra_parameters",
          "[agent_preset_frontmatter][tool_config]") {
    auto preset = Parse(
        "---\n"
        "name: a\n"
        "tool_config:\n"
        "  python:\n"
        "    venv: .venv\n"
        "---\n"
        "body\n");
    CHECK(preset.extra_parameters.empty());
}

TEST_CASE("ParseAgentPresetFrontmatter: malformed tool_config throws",
          "[agent_preset_frontmatter][tool_config]") {
    // A scalar is not a namespace map.
    CHECK_THROWS_AS(Parse("---\nname: a\ntool_config: .venv\n---\nb\n"), std::runtime_error);
    // A sequence is not a namespace map either.
    CHECK_THROWS_AS(Parse("---\nname: a\ntool_config: [a, b]\n---\nb\n"), std::runtime_error);
    // An empty-string namespace key would be unreachable by any tool.
    CHECK_THROWS_AS(Parse("---\nname: a\ntool_config:\n  \"\": {}\n---\nb\n"), std::runtime_error);
}


TEST_CASE("LoadAgentPresetFrontmatter: an oversized file is refused before the read runs",
          "[agent_preset_frontmatter][invariant]") {
    // agents/*.md is UNTRUSTED, project-local content (walked ahead of the
    // operator's own config_dir -- see AgentPresetRegistry::ResolveUncached),
    // and yaml-cpp's recursive-descent parser has no built-in size or depth
    // limit. A file over the cap must be refused by NAME (not silently
    // truncated, not attempted) before the read even opens the file.
    testing::TempDir dir;
    const auto path = dir.path() / "oversized.md";
    {
        std::ofstream out(path, std::ios::binary);
        out << "---\nname: build\n---\n";
        // Comfortably over the 1 MiB cap.
        out << std::string(2 << 20, 'x');
    }
    CHECK_THROWS_AS(LoadAgentPresetFrontmatter(path),
                    std::runtime_error);
}

TEST_CASE("LoadAgentPresetFrontmatter: a normally-sized file is unaffected by the cap",
          "[agent_preset_frontmatter]") {
    testing::TempDir dir;
    const auto path = dir.path() / "normal.md";
    {
        std::ofstream out(path);
        out << "---\nname: build\n---\nbody\n";
    }
    const auto preset = LoadAgentPresetFrontmatter(path);
    CHECK(preset.name == "build");
}


TEST_CASE("ParseAgentPresetFrontmatter: removed fields name their replacement, all at once",
          "[agent_preset_frontmatter]") {
    using Catch::Matchers::ContainsSubstring;
    const std::string preset =
        "---\nname: a\n"
        "allowed_mcp_servers: [ida]\n"
        "mcp_permissions: {ida: allow}\n"
        "allowed_skills: {x: allow}\n"
        "---\nb\n";
    CHECK_THROWS_WITH(Parse(preset), ContainsSubstring("'allowed_mcp_servers' was removed -- use "
                                                       "tool_sources: {mcp:"));
    CHECK_THROWS_WITH(Parse(preset), ContainsSubstring("'mcp_permissions' was removed -- use "
                                                       "plugins: [{mcp: {servers:"));
    CHECK_THROWS_WITH(Parse(preset), ContainsSubstring("'allowed_skills' was removed -- use "
                                                       "plugins: [{skills:"));
    // Only removed fields: no hint about provider parameters.
    CHECK_THROWS_WITH(Parse(preset), !ContainsSubstring("parameters:"));
    // A plain unknown key still gets it.
    CHECK_THROWS_WITH(Parse("---\nname: a\ntemprature: 1\n---\nb\n"),
                      ContainsSubstring("unknown field 'temprature'") &&
                          ContainsSubstring("parameters:"));
}

TEST_CASE("ParseAgentPresetFrontmatter: the old permission fields point at the migration",
          "[agent_preset_frontmatter][permissions]") {
    // A preset written for the category model must not load with its rules
    // silently dropped: each old field is an error naming what replaced it
    // and the command that rewrites the file.
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(Parse("---\nname: a\nprovider: main\nmodel: m\n---\nb\n"),
                      ContainsSubstring("'provider' was removed -- name the model with its "
                                        "provider: model: <provider>/<model>"));
    CHECK_THROWS_WITH(Parse("---\nname: a\nallowed_tools: [read]\n---\nb\n"),
                      ContainsSubstring("'allowed_tools' was removed -- list the tools in tools:") &&
                          ContainsSubstring("--migrate-config"));
    CHECK_THROWS_WITH(Parse("---\nname: a\npermission_mode:\n  execute: deny\n---\nb\n"),
                      ContainsSubstring("'permission_mode' was removed -- permissions live on the "
                                        "plugin entries") &&
                          ContainsSubstring("--migrate-config"));
    CHECK_THROWS_WITH(Parse("---\nname: a\npermission:\n  bash: ask\n---\nb\n"),
                      ContainsSubstring("'permission' was removed") &&
                          ContainsSubstring("--migrate-config"));
    CHECK_THROWS_WITH(Parse("---\nname: a\nplugin_permissions:\n  skills: [x]\n---\nb\n"),
                      ContainsSubstring("'plugin_permissions' was removed -- a plugin's slice is "
                                        "its entry") &&
                          ContainsSubstring("--migrate-config"));
}

TEST_CASE("ParseAgentPresetFrontmatter: context_contributors is enable or disable",
          "[agent_preset_frontmatter]") {
    using Catch::Matchers::ContainsSubstring;
    const auto absent = Parse("---\nname: a\n---\nb\n").context_contributors;
    CHECK_FALSE(absent.enable.has_value());
    CHECK(absent.disable.empty());

    const auto none =
        Parse("---\nname: a\ncontext_contributors: {enable: []}\n---\nb\n").context_contributors;
    REQUIRE(none.enable.has_value());
    CHECK(none.enable->empty());

    const auto only = Parse(
        "---\nname: a\ncontext_contributors: {enable: [project-context]}\n---\nb\n")
                          .context_contributors;
    REQUIRE(only.enable.has_value());
    CHECK(*only.enable == std::vector<std::string>{"project-context"});

    const auto minus =
        Parse("---\nname: a\ncontext_contributors:\n  disable: [memory]\n---\nb\n")
            .context_contributors;
    CHECK_FALSE(minus.enable.has_value());
    CHECK(minus.disable == std::vector<std::string>{"memory"});

    CHECK_THROWS_WITH(
        Parse("---\nname: a\ncontext_contributors: {enable: [a], disable: [b]}\n---\nb\n"),
        ContainsSubstring("enable OR disable"));
    CHECK_THROWS_WITH(Parse("---\nname: a\ncontext_contributors: {only: [a]}\n---\nb\n"),
                      ContainsSubstring("unknown context_contributors field 'only'"));
    CHECK_THROWS_WITH(Parse("---\nname: a\ncontext_contributors: [memory]\n---\nb\n"),
                      ContainsSubstring("must be a map"));
    CHECK_THROWS_WITH(Parse("---\nname: a\ncontext_contributors: {enable: memory}\n---\nb\n"),
                      ContainsSubstring("context_contributors.enable must be a list"));
    CHECK_THROWS_WITH(Parse("---\nname: a\ncontext_contributors: {disable: [\"\"]}\n---\nb\n"),
                      ContainsSubstring("non-empty plugin names"));
}

TEST_CASE("ParseAgentPresetFrontmatter: tool_choice is auto, required or final", "[agent_preset_frontmatter]") {
    CHECK(Parse("---\nname: a\n---\nb\n").tool_choice == PresetToolChoice::Auto);
    CHECK(Parse("---\nname: a\ntool_choice: auto\n---\nb\n").tool_choice ==
          PresetToolChoice::Auto);
    CHECK(Parse("---\nname: a\ntool_choice: required\n---\nb\n").tool_choice ==
          PresetToolChoice::Required);
    CHECK(Parse("---\nname: a\ntool_choice: final\n---\nb\n").tool_choice ==
          PresetToolChoice::Final);
    CHECK_THROWS_AS(Parse("---\nname: a\ntool_choice: submit_result\n---\nb\n"), std::runtime_error);
    CHECK_THROWS_AS(Parse("---\nname: a\ntool_choice: [required]\n---\nb\n"), std::runtime_error);
}

TEST_CASE("ParseAgentPresetFrontmatter: retention names a class, never a duration",
          "[agent_preset_frontmatter][retention]") {
    CHECK(Parse("---\nname: node\nretention: runs\n---\nbody\n").retention == "runs");
    CHECK(Parse("---\nname: build\n---\nbody\n").retention.empty());
    CHECK_THROWS_AS(Parse("---\nname: node\nretention: 7 days\n---\nbody\n"),
                    std::runtime_error);
}

TEST_CASE("ParseAgentPresetFrontmatter: a duration is refused even when slug-shaped",
          "[agent_preset_frontmatter][retention]") {
    for (const char* value : {"7d", "90m", "12h", "2w", "0"}) {
        INFO(value);
        CHECK_THROWS_AS(Parse(std::string("---\nname: node\nretention: ") + value + "\n---\nb\n"),
                        std::runtime_error);
    }
}

TEST_CASE("ParseAgentPresetFrontmatter: a mode that is there but not a word is refused",
          "[agent_preset_frontmatter][regression]") {
    // Read as the default (all): a typo silently changed where the preset showed.
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(Parse("---\nname: a\nmode: [subagent]\n---\nb\n"),
                      ContainsSubstring("mode must be one of"));
    CHECK_THROWS_WITH(Parse("---\nname: a\nmode:\n---\nb\n"),
                      ContainsSubstring("mode must be one of"));
    CHECK(Parse("---\nname: a\n---\nb\n").mode == AgentMode::All);
}

TEST_CASE("ParseAgentPresetFrontmatter: aliases and nesting cannot grow a value without bound",
          "[agent_preset_frontmatter][regression]") {
    // Each anchor repeats the last ten times: under 1 KiB of YAML that lowered
    // to 10^8 values. The byte cap did not bound it; the value budget does.
    using Catch::Matchers::ContainsSubstring;
    std::string yaml = "---\nname: a\nparameters:\n  l0: &l0 [x, x, x, x, x, x, x, x, x, x]\n";
    for (int level = 1; level <= 8; ++level) {
        const std::string prev = "*l" + std::to_string(level - 1);
        yaml += "  l" + std::to_string(level) + ": &l" + std::to_string(level) + " [";
        for (int i = 0; i < 10; ++i) yaml += (i == 0 ? "" : ", ") + prev;
        yaml += "]\n";
    }
    yaml += "---\nb\n";
    CHECK_THROWS_WITH(Parse(yaml), ContainsSubstring("values (an alias repeated?)"));

    std::string deep = "---\nname: a\nparameters:\n  deep: ";
    for (int i = 0; i < 100; ++i) deep += "[";
    for (int i = 0; i < 100; ++i) deep += "]";
    deep += "\n---\nb\n";
    CHECK_THROWS_WITH(Parse(deep), ContainsSubstring("nests deeper than"));

    // An alias to one long string, repeated: few values, many bytes.
    std::string wide = "---\nname: a\nparameters:\n  big: &b \"" + std::string(200000, 'x') +
                       "\"\n  copies: [";
    for (int i = 0; i < 40; ++i) wide += (i == 0 ? "*b" : ", *b");
    wide += "]\n---\nb\n";
    CHECK_THROWS_WITH(Parse(wide), ContainsSubstring("bytes (an alias repeated?)"));

    // The same in a list another decoder copies out.
    std::string listed = "---\nname: a\ndescription: &b \"" + std::string(200000, 'x') +
                         "\"\ntool_sources:\n  src: [";
    for (int i = 0; i < 40; ++i) listed += (i == 0 ? "*b" : ", *b");
    listed += "]\n---\nb\n";
    CHECK_THROWS_WITH(Parse(listed), ContainsSubstring("bytes (an alias repeated?)"));

    // An alias used a few times is fine.
    const auto ok = Parse("---\nname: a\nparameters:\n  stop: &s [\"x\"]\n  again: *s\n---\nb\n");
    CHECK(ok.extra_parameters.at("again") == json::array({"x"}));
}

TEST_CASE("ParseAgentPresetFrontmatter: a key starting with // is refused, at any depth",
          "[agent_preset_frontmatter]") {
    using Catch::Matchers::ContainsSubstring;
    // "//" keys are comments in the JSON config files, not in this YAML: one
    // here was silently dropped (a plugin's slice reader skips them too) or,
    // under parameters:, sent to the provider. Each is named with where it sits.
    const auto refused = [](const std::string& frontmatter, const std::string& where) {
        CAPTURE(frontmatter);
        CHECK_THROWS_WITH(Parse("---\nname: a\n" + frontmatter + "---\nb\n"),
                          ContainsSubstring(where) &&
                              ContainsSubstring("starts with //, which marks a comment in a "
                                                "JSON file, not in YAML frontmatter: write it "
                                                "as a # comment"));
    };
    // At the top, among the other unknown fields, all at once.
    refused("\"// why\": a note\n", "unknown field '// why'");
    CHECK_THROWS_WITH(Parse("---\nname: a\n\"//\": x\ntemprature: 1\n---\nb\n"),
                      ContainsSubstring("unknown field '//'") &&
                          ContainsSubstring("unknown field 'temprature'"));
    // Inside the values the parser lowers, and the keys it decodes itself.
    refused("plugins:\n  - tools-bash: {default: ask, \"// note\": x}\n",
            "plugins entry 'tools-bash': key '// note'");
    refused("tools:\n  - bash: {deep: [{\"//\": x}]}\n", "tools entry 'bash': key '//'");
    refused("tools:\n  - \"// bash\": allow\n", "tools: key '// bash'");
    refused("parameters:\n  \"// temp\": 1\n", "parameters: key '// temp'");
    refused("parameters:\n  response_format: {\"// x\": 1}\n",
            "parameters.response_format: key '// x'");
    refused("tool_config:\n  \"// python\": {}\n", "tool_config: key '// python'");
    refused("tool_config:\n  python:\n    \"// pin\": later\n", "tool_config.python: key '// pin'");
    refused("tool_sources:\n  \"// mcp\": [a]\n", "tool_sources: key '// mcp'");
    refused("context_contributors:\n  \"// why\": x\n", "context_contributors: key '// why'");

    // A VALUE starting with // is no key, and a # comment is a comment.
    const auto ok = Parse("---\nname: a\n# a comment\ndescription: \"// not a key\"\n"
                          "plugins:\n  - tools-bash: {allow: [\"rm -* //*\"]}\n---\nb\n");
    CHECK(ok.description == "// not a key");
    CHECK(ok.plugin_slices.at("tools-bash").at("allow") == json::array({"rm -* //*"}));
}

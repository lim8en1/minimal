#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <memory>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "fakes.hpp"
#include "minimal/agent/permission.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_spec.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "tools-bash/permission.hpp"
#include "tools-fs/permission.hpp"

using namespace minimal::tools;
using Catch::Matchers::ContainsSubstring;
using json = nlohmann::json;

namespace {

// One path-bearing pattern tool and one with no subject at all: the two
// shapes the slice validation distinguishes.
PermissionSpec MixedSpec() {
    return {.tools = {{"read", PermissionMode::AlwaysAllow, PatternSubjectKind::kPath, true,
                       {"**/.env"}},
                      {"fetch", PermissionMode::Ask}},
            .out_of_workdir = PermissionMode::Ask};
}

// A spec of no-subject tools only (checklist's shape).
PermissionSpec PlainSpec() { return {.tools = {{"checklist", PermissionMode::AlwaysAllow}}}; }

std::string ParseError(const PermissionSpec& spec, const json& slice) {
    try {
        (void)ParseStandardSlice(spec, slice, "where");
    } catch (const std::runtime_error& e) {
        return e.what();
    }
    return {};
}

std::vector<std::string> Globs(const ModeRule& rule, PermissionMode mode) {
    std::vector<std::string> out;
    for (const auto& pattern : rule.patterns) {
        if (pattern.mode == mode) out.push_back(pattern.glob);
    }
    return out;
}

PatternSubjects Path(std::string path) {
    PatternSubjects s;
    s.whole = std::move(path);
    return s;
}

PatternSubjects Command(std::string line) {
    PatternSubjects s;
    s.whole = line;
    s.stages = {std::move(line)};
    return s;
}

}  // namespace

// --- ParseStandardSlice ------------------------------------------------------

TEST_CASE("a null slice parses to nothing; a bare mode is the default shorthand",
          "[permission_spec]") {
    const auto empty = ParseStandardSlice(MixedSpec(), nullptr, "where");
    CHECK(empty.plugin.call.empty());
    CHECK_FALSE(empty.plugin.outside.has_value());
    CHECK(empty.tools.empty());

    const auto shorthand = ParseStandardSlice(MixedSpec(), "deny", "where");
    REQUIRE(shorthand.plugin.call.mode.has_value());
    CHECK(*shorthand.plugin.call.mode == PermissionMode::AlwaysDeny);
}

TEST_CASE("a full slice parses plugin, tool and out_of_workdir keys", "[permission_spec]") {
    const auto slice = ParseStandardSlice(
        MixedSpec(),
        json::parse(R"({"// why": "comments are skipped",
                        "default": "ask", "allow": "src/**", "deny": ["**/secret"],
                        "out_of_workdir": {"default": "deny", "allow": ["/tmp/**"]},
                        "read": {"default": "allow", "out_of_workdir": "allow"},
                        "fetch": "deny"})"),
        "where");
    CHECK(slice.plugin.call.mode == PermissionMode::Ask);
    CHECK(slice.plugin.call.allow == std::vector<std::string>{"src/**"});
    CHECK(slice.plugin.call.deny == std::vector<std::string>{"**/secret"});
    CHECK_FALSE(slice.plugin.call.ask.has_value());
    REQUIRE(slice.plugin.outside.has_value());
    CHECK(slice.plugin.outside->mode == PermissionMode::AlwaysDeny);
    CHECK(slice.plugin.outside->allow == std::vector<std::string>{"/tmp/**"});
    REQUIRE(slice.tools.size() == 2);
    CHECK(slice.tools.at("read").call.mode == PermissionMode::AlwaysAllow);
    REQUIRE(slice.tools.at("read").outside.has_value());
    CHECK(slice.tools.at("read").outside->mode == PermissionMode::AlwaysAllow);
    CHECK(slice.tools.at("fetch").call.mode == PermissionMode::AlwaysDeny);
}

TEST_CASE("slice validation names the offending key", "[permission_spec]") {
    SECTION("an unknown plugin-level key lists what is accepted") {
        const auto error = ParseError(MixedSpec(), json{{"bogus", "allow"}});
        CHECK_THAT(error, ContainsSubstring("where.bogus"));
        CHECK_THAT(error, ContainsSubstring("unknown key"));
        CHECK_THAT(error, ContainsSubstring("read, fetch"));
    }
    SECTION("an unknown key inside a tool entry") {
        const auto error = ParseError(MixedSpec(), json{{"read", {{"sometimes", "allow"}}}});
        CHECK_THAT(error, ContainsSubstring("where.read.sometimes: unknown key"));
    }
    SECTION("patterns on a tool that has no pattern subject") {
        const auto error = ParseError(MixedSpec(), json{{"fetch", {{"allow", {"x"}}}}});
        CHECK_THAT(error, ContainsSubstring("where.fetch.allow"));
        CHECK_THAT(error, ContainsSubstring("takes no pattern rules"));
    }
    SECTION("plugin-level patterns when no tool of the plugin has a subject") {
        const auto error = ParseError(PlainSpec(), json{{"deny", {"x"}}});
        CHECK_THAT(error, ContainsSubstring("where.deny"));
        CHECK_THAT(error, ContainsSubstring("takes no pattern rules"));
    }
    SECTION("out_of_workdir on a tool that takes no path") {
        const auto error = ParseError(MixedSpec(), json{{"fetch", {{"out_of_workdir", "allow"}}}});
        CHECK_THAT(error, ContainsSubstring("where.fetch.out_of_workdir"));
        CHECK_THAT(error, ContainsSubstring("'fetch' takes no path"));
    }
    SECTION("plugin-level out_of_workdir when no tool of the plugin takes a path") {
        const auto error = ParseError(PlainSpec(), json{{"out_of_workdir", "allow"}});
        CHECK_THAT(error, ContainsSubstring("no tool of this plugin takes a path"));
    }
    SECTION("a mode outside allow|ask|deny") {
        CHECK_THAT(ParseError(MixedSpec(), "yes"), ContainsSubstring("expected \"allow\""));
        CHECK_THAT(ParseError(MixedSpec(), json{{"default", "always"}}),
                   ContainsSubstring("where.default"));
        CHECK_THAT(ParseError(MixedSpec(), json{{"read", true}}),
                   ContainsSubstring("where.read: expected a mode or an object"));
    }
    SECTION("a glob list that is not strings") {
        CHECK_THAT(ParseError(MixedSpec(), json{{"allow", {1}}}),
                   ContainsSubstring("non-empty glob strings"));
        CHECK_THAT(ParseError(MixedSpec(), json{{"allow", {""}}}),
                   ContainsSubstring("non-empty glob strings"));
        // The scalar shorthand too: an empty `deny` would replace the
        // spec's default denies with a glob that matches nothing.
        CHECK_THAT(ParseError(MixedSpec(), json{{"deny", ""}}),
                   ContainsSubstring("where.deny: expected a non-empty glob"));
    }
    SECTION("a slice that is neither a mode nor an object") {
        CHECK_THAT(ParseError(MixedSpec(), json::array()),
                   ContainsSubstring("expected a mode or an object"));
    }
}

// --- ResolveSpec -------------------------------------------------------------

TEST_CASE("with no slices a spec resolves to its own defaults", "[permission_spec]") {
    const auto rules = ResolveSpec(minimal::tools_fs::MakePermissionSpec(), "tools-fs", nullptr,
                                   nullptr);
    REQUIRE(rules.size() == 3);
    const ToolRule& read = rules.at("read");
    CHECK(read.call.mode == PermissionMode::AlwaysAllow);
    CHECK(read.call.source == "tools-fs default");
    CHECK(Globs(read.call, PermissionMode::AlwaysDeny) ==
          std::vector<std::string>{"**/.env", "**/.env.*"});
    REQUIRE(read.outside.has_value());
    CHECK(read.outside->mode == PermissionMode::Ask);
    CHECK(read.outside->patterns.empty());
    CHECK(rules.at("write").call.mode == PermissionMode::Ask);
    CHECK(rules.at("edit").call.mode == PermissionMode::Ask);

    // A tool that is not path-confined has no outside rule at all.
    const auto bash = ResolveSpec(minimal::tools_bash::MakePermissionSpec(), "tools-bash",
                                  nullptr, nullptr);
    CHECK_FALSE(bash.at("bash").outside.has_value());
    CHECK(bash.at("bash").call.patterns.empty());
}

TEST_CASE("layer precedence: preset tool > preset plugin > operator tool > operator plugin > "
          "default",
          "[permission_spec]") {
    const PermissionSpec spec = minimal::tools_fs::MakePermissionSpec();
    auto resolve = [&](const json& op, const json& preset) {
        const StandardSlice o = ParseStandardSlice(spec, op, "op");
        const StandardSlice p = ParseStandardSlice(spec, preset, "preset");
        return ResolveSpec(spec, "tools-fs", &o, &p);
    };

    // Operator plugin-level: every tool of the plugin.
    auto rules = resolve(json{{"default", "deny"}}, nullptr);
    CHECK(rules.at("read").call.mode == PermissionMode::AlwaysDeny);
    CHECK(rules.at("write").call.mode == PermissionMode::AlwaysDeny);
    CHECK(rules.at("read").call.source == "plugins.d/tools-fs.json");

    // Operator tool-level beats operator plugin-level.
    rules = resolve(json{{"default", "deny"}, {"write", "allow"}}, nullptr);
    CHECK(rules.at("write").call.mode == PermissionMode::AlwaysAllow);
    CHECK(rules.at("read").call.mode == PermissionMode::AlwaysDeny);

    // Preset plugin-level beats operator tool-level.
    rules = resolve(json{{"default", "deny"}, {"write", "allow"}}, json{{"default", "ask"}});
    CHECK(rules.at("write").call.mode == PermissionMode::Ask);
    CHECK(rules.at("write").call.source == "preset");

    // Preset tool-level beats preset plugin-level.
    rules = resolve(json{{"default", "deny"}}, json{{"default", "ask"}, {"read", "allow"}});
    CHECK(rules.at("read").call.mode == PermissionMode::AlwaysAllow);
    CHECK(rules.at("edit").call.mode == PermissionMode::Ask);

    // A layer that does not set a key leaves the lower layer's value.
    rules = resolve(json{{"write", "allow"}}, json{{"read", "deny"}});
    CHECK(rules.at("write").call.mode == PermissionMode::AlwaysAllow);
    CHECK(rules.at("edit").call.mode == PermissionMode::Ask);
    CHECK(rules.at("edit").call.source == "tools-fs default");
}

TEST_CASE("a key a layer sets replaces the lower layer's value wholesale",
          "[permission_spec]") {
    const PermissionSpec spec = minimal::tools_fs::MakePermissionSpec();
    auto resolve = [&](const json& op, const json& preset) {
        const StandardSlice o = ParseStandardSlice(spec, op, "op");
        const StandardSlice p = ParseStandardSlice(spec, preset, "preset");
        return ResolveSpec(spec, "tools-fs", &o, &p);
    };

    SECTION("a preset `deny` replaces the dotenv default") {
        const auto rules = resolve(nullptr, json{{"read", {{"deny", {"secrets/**"}}}}});
        CHECK(Globs(rules.at("read").call, PermissionMode::AlwaysDeny) ==
              std::vector<std::string>{"secrets/**"});
        // Only for the tool the preset named.
        CHECK(Globs(rules.at("write").call, PermissionMode::AlwaysDeny) ==
              std::vector<std::string>{"**/.env", "**/.env.*"});
    }
    SECTION("an empty `deny` drops the default outright") {
        const auto rules = resolve(json{{"deny", json::array()}}, nullptr);
        CHECK(Globs(rules.at("read").call, PermissionMode::AlwaysDeny).empty());
    }
    SECTION("setting another key keeps the default deny") {
        const auto rules = resolve(nullptr, json{{"allow", {"src/**"}}});
        CHECK(Globs(rules.at("read").call, PermissionMode::AlwaysAllow) ==
              std::vector<std::string>{"src/**"});
        CHECK(Globs(rules.at("read").call, PermissionMode::AlwaysDeny) ==
              std::vector<std::string>{"**/.env", "**/.env.*"});
    }
    SECTION("lists from two layers never merge") {
        const auto rules = resolve(json{{"ask", {"a/**"}}}, json{{"ask", {"b/**"}}});
        CHECK(Globs(rules.at("write").call, PermissionMode::Ask) ==
              std::vector<std::string>{"b/**"});
    }
    SECTION("out_of_workdir is one key: the most specific layer's rule wins whole") {
        const auto rules = resolve(json{{"out_of_workdir", {{"default", "allow"},
                                                            {"deny", {"/etc/**"}}}}},
                                   json{{"write", {{"out_of_workdir", "deny"}}}});
        REQUIRE(rules.at("write").outside.has_value());
        CHECK(rules.at("write").outside->mode == PermissionMode::AlwaysDeny);
        CHECK(rules.at("write").outside->patterns.empty());
        CHECK(rules.at("write").outside->source == "preset");
        // The other tools keep the operator's rule, patterns included.
        CHECK(rules.at("read").outside->mode == PermissionMode::AlwaysAllow);
        CHECK(Globs(*rules.at("read").outside, PermissionMode::AlwaysDeny) ==
              std::vector<std::string>{"/etc/**"});
    }
}

TEST_CASE("plugin-level patterns skip a tool that takes none", "[permission_spec]") {
    // The plugin-level `allow` is legal (read takes patterns) but must not
    // become rules on fetch, whose calls have no subject to match.
    const PermissionSpec spec = MixedSpec();
    const StandardSlice preset = ParseStandardSlice(spec, json{{"allow", {"x"}}}, "preset");
    const auto rules = ResolveSpec(spec, "mixed", nullptr, &preset);
    CHECK(rules.at("fetch").call.patterns.empty());
    CHECK_FALSE(rules.at("fetch").outside.has_value());
    CHECK(Globs(rules.at("read").call, PermissionMode::AlwaysAllow) ==
          std::vector<std::string>{"x"});
}

TEST_CASE("resolved rules decide calls through PermissionPolicy", "[permission_spec]") {
    // End to end over the real tools-fs spec: the dotenv default denies by
    // path, the rest of the tool's default stands.
    PermissionPolicy policy;
    policy.tools = ResolveSpec(minimal::tools_fs::MakePermissionSpec(), "tools-fs", nullptr,
                               nullptr);
    PermissionReason why;
    CHECK(policy.mode_for("read", Path("/proj/.env"), true, &why) == PermissionMode::AlwaysDeny);
    CHECK(why.text == "pattern `**/.env`=deny");
    CHECK(policy.mode_for("read", Path("/proj/main.cpp"), true, &why) ==
          PermissionMode::AlwaysAllow);
    CHECK(why.text == "tools-fs default: read=allow");
    CHECK(policy.outside_mode_for("read", std::filesystem::path("/etc/hosts")) ==
          PermissionMode::Ask);
}

TEST_CASE("a refining rule follows its sibling until it is set itself", "[permission_spec]") {
    // bash_redirect refines bash (mode_of): unset, a redirect answers as the
    // command would; only its own keys add patterns.
    const PermissionSpec bash = minimal::tools_bash::MakePermissionSpec();
    const auto resolve = [&](const json& preset) {
        const StandardSlice slice = ParseStandardSlice(bash, preset, "preset");
        return ResolveSpec(bash, "tools-bash", nullptr, &slice);
    };

    const auto plain = resolve(nullptr);
    CHECK(plain.at("bash_redirect").call.mode == PermissionMode::Ask);
    CHECK(plain.at("bash_redirect").outside->mode == PermissionMode::Ask);

    const auto strict = resolve(json{{"default", "deny"}, {"allow", {"jq *"}}});
    const ToolRule& redirect = strict.at("bash_redirect");
    CHECK(redirect.call.mode == PermissionMode::AlwaysDeny);
    CHECK(redirect.outside->mode == PermissionMode::AlwaysDeny);
    // bash's command globs are not path rules: only the dotenv denies remain.
    for (const auto& pattern : redirect.call.patterns) {
        CHECK(pattern.mode == PermissionMode::AlwaysDeny);
    }

    // A redirect outside the project is a write there: it asks however
    // freely bash runs, as the write tool does.
    for (const json& open : {json{{"bash", "allow"}}, json{{"default", "allow"}}}) {
        const auto trusting = resolve(open);
        CHECK(trusting.at("bash_redirect").call.mode == PermissionMode::AlwaysAllow);
        CHECK(trusting.at("bash_redirect").outside->mode == PermissionMode::Ask);
        CHECK(trusting.at("bash_redirect").outside->source == "tools-bash default");
    }
    // `out_of_workdir` with patterns but no mode keeps that floor.
    const auto patterned = resolve(json{{"default", "allow"},
                                        {"out_of_workdir", {{"allow", {"/tmp/**"}}}}});
    CHECK(patterned.at("bash_redirect").outside->mode == PermissionMode::Ask);
    // Set outright, it is the operator's answer.
    const auto outward = resolve(json{{"default", "allow"}, {"out_of_workdir", "allow"}});
    CHECK(outward.at("bash_redirect").outside->mode == PermissionMode::AlwaysAllow);

    const auto own = resolve(json{{"default", "allow"},
                                  {"bash_redirect", {{"default", "ask"}, {"allow", {"**/out/**"}}}},
                                  {"out_of_workdir", "deny"}});
    CHECK(own.at("bash_redirect").call.mode == PermissionMode::Ask);
    CHECK(own.at("bash_redirect").call.source == "preset");
    CHECK(own.at("bash_redirect").outside->mode == PermissionMode::AlwaysDeny);
    CHECK(own.at("bash").call.mode == PermissionMode::AlwaysAllow);
}

TEST_CASE("a preset's plugin-level out_of_workdir beats the operator's tool-level one",
          "[permission_spec]") {
    // preset tool > preset plugin > operator tool > operator plugin holds for
    // a refining rule's outside fold too: the operator's tool-level allow
    // used to be consulted before the preset's plugin-level deny.
    const PermissionSpec bash = minimal::tools_bash::MakePermissionSpec();
    const StandardSlice op = ParseStandardSlice(
        bash, json{{"bash_redirect", {{"out_of_workdir", "allow"}}}}, "op");
    const StandardSlice preset =
        ParseStandardSlice(bash, json{{"out_of_workdir", "deny"}}, "preset");
    const auto rules = ResolveSpec(bash, "tools-bash", &op, &preset);
    CHECK(rules.at("bash_redirect").outside->mode == PermissionMode::AlwaysDeny);
    CHECK(rules.at("bash_redirect").outside->source == "preset");

    // With no preset key the operator's tool-level entry still governs.
    const auto alone = ResolveSpec(bash, "tools-bash", &op, nullptr);
    CHECK(alone.at("bash_redirect").outside->mode == PermissionMode::AlwaysAllow);
}

TEST_CASE("the allow-only section says what the rules decide", "[permission_spec]") {
    // A headless session is told its rules up front; what the section says
    // must be what the policy then answers.
    const PermissionSpec bash = minimal::tools_bash::MakePermissionSpec();
    const PermissionSpec fs = minimal::tools_fs::MakePermissionSpec();
    const StandardSlice bash_slice = ParseStandardSlice(
        bash, json{{"default", "deny"}, {"allow", {"git log *"}}, {"deny", {"git log *--output*"}}},
        "preset");
    const StandardSlice fs_slice = ParseStandardSlice(
        fs, json{{"write", {{"default", "deny"}, {"allow", {"**/reviews/**"}}}}}, "preset");
    PermissionPolicy policy;
    policy.tools = ResolveSpec(bash, "tools-bash", nullptr, &bash_slice);
    policy.tools.merge(ResolveSpec(fs, "tools-fs", nullptr, &fs_slice));

    const ModelRules skills{"`skill`, by skill name",
                            {{"`review`", PermissionMode::AlwaysAllow, {}}}};
    const std::string text =
        DescribeAllowOnly(policy, {"bash", "read", "write", "edit", "nobody"}, {skills}, false);
    CHECK_THAT(text, ContainsSubstring("- `bash`: only commands matching `git log *`, never "
                                       "`git log *--output*`\n"));
    CHECK_THAT(text, ContainsSubstring("- `read`: allowed, except paths matching `**/.env`, "
                                       "`**/.env.*`; outside the project: denied\n"));
    CHECK_THAT(text, ContainsSubstring("- `write`: only paths matching `**/reviews/**`, never "
                                       "`**/.env`, `**/.env.*`; outside the project: denied\n"));
    CHECK_THAT(text, ContainsSubstring("- `edit`: denied; outside the project: denied\n"));
    CHECK_THAT(text, ContainsSubstring("- `nobody`: denied\n"));
    CHECK_THAT(text, ContainsSubstring("- `skill`, by skill name: `review`=allow (ask counts as "
                                       "denied)\n"));
    CHECK_THAT(text, ContainsSubstring("`*` matches anything"));  // the notation, explained
    CHECK_THAT(text, ContainsSubstring("each `$(...)` or backtick substitution"));
    CHECK_THAT(text, !ContainsSubstring("may deny more"));

    // And the policy agrees, once AllowOnly folds ask to deny.
    const auto allow_only = [&](const std::string& tool, const PatternSubjects& subjects) {
        return apply_run_mode(policy.mode_for(tool, subjects, tool != "bash", nullptr),
                              PermissionRunMode::AllowOnly);
    };
    CHECK(allow_only("bash", Command("git log -1")) == PermissionMode::AlwaysAllow);
    CHECK(allow_only("bash", Command("git log --output=x")) == PermissionMode::AlwaysDeny);
    CHECK(allow_only("bash", Command("rm -rf x")) == PermissionMode::AlwaysDeny);
    CHECK(allow_only("write", Path("/p/reviews/a.md")) == PermissionMode::AlwaysAllow);
    CHECK(allow_only("edit", Path("/p/a.cpp")) == PermissionMode::AlwaysDeny);

    // A shell rule is only explained where a shell tool is offered.
    CHECK_THAT(DescribeAllowOnly(policy, {"read"}, {}, true),
               !ContainsSubstring("substitution") && ContainsSubstring("may deny more"));
}

TEST_CASE("the denied section lists only what no prompt can approve", "[permission_spec]") {
    // Outside allow-only an ask reaches a human; what the model must be told
    // up front is what is denied outright.
    const PermissionSpec bash = minimal::tools_bash::MakePermissionSpec();
    const PermissionSpec fs = minimal::tools_fs::MakePermissionSpec();
    const StandardSlice bash_slice = ParseStandardSlice(
        bash, json{{"default", "ask"}, {"deny", {"git push *"}}}, "preset");
    const StandardSlice fs_slice = ParseStandardSlice(
        fs, json{{"write", {{"default", "deny"}, {"allow", {"**/reviews/**"}}}}}, "preset");
    PermissionPolicy policy;
    policy.tools = ResolveSpec(bash, "tools-bash", nullptr, &bash_slice);
    policy.tools.merge(ResolveSpec(fs, "tools-fs", nullptr, &fs_slice));

    const ModelRules skills{"`skill`, by skill name",
                            {{"`review`", PermissionMode::AlwaysAllow, {}}}};
    const ModelRules web{"web_fetch and web_search, by host",
                         {{"`*`", PermissionMode::Ask, {}},
                          {"`evil.example`", PermissionMode::AlwaysDeny, {}}}};
    // A denial worded without `=deny` still counts: the filter reads the mode.
    const ModelRules preloaded{
        "`skill`, by skill name",
        {{"`style`", PermissionMode::AlwaysDeny, "already in your context"}}};
    const std::string text = DescribeDenied(policy, {"bash", "read", "write", "nobody"},
                                            {skills, web}, false);
    CHECK_THAT(text, ContainsSubstring("- `bash`: commands matching `git push *`\n"));
    CHECK_THAT(text, ContainsSubstring("- `read`: paths matching `**/.env`, `**/.env.*`"));
    CHECK_THAT(text, ContainsSubstring("- `write`: denied, except paths matching `**/reviews/**` "
                                       "(never `**/.env`, `**/.env.*`)"));
    CHECK_THAT(text, !ContainsSubstring("`nobody`"));  // no rule: it asks
    CHECK_THAT(text, ContainsSubstring("- web_fetch and web_search, by host: `*`=ask, "
                                       "`evil.example`=deny\n"));
    CHECK_THAT(text, !ContainsSubstring("`review`"));  // denies nothing
    CHECK_THAT(text, ContainsSubstring("a denied pattern on any part denies the whole command"));

    // And the policy agrees, whatever the run mode does to an ask.
    for (const auto run_mode : {PermissionRunMode::Normal, PermissionRunMode::Bypass}) {
        const auto mode = [&](const std::string& tool, const PatternSubjects& subjects) {
            return apply_run_mode(policy.mode_for(tool, subjects, tool != "bash", nullptr),
                                  run_mode);
        };
        CHECK(mode("bash", Command("git push -f")) == PermissionMode::AlwaysDeny);
        CHECK(mode("bash", Command("ls")) != PermissionMode::AlwaysDeny);
        CHECK(mode("write", Path("/p/a.cpp")) == PermissionMode::AlwaysDeny);
        CHECK(mode("write", Path("/p/reviews/a.md")) != PermissionMode::AlwaysDeny);
    }

    // Nothing denied, nothing to say.
    PermissionPolicy open;
    open.tools = ResolveSpec(bash, "tools-bash", nullptr, nullptr);
    CHECK(DescribeDenied(open, {"bash"}, {skills}, false).empty());
    CHECK_THAT(DescribeDenied(open, {"bash"}, {preloaded}, false),
               ContainsSubstring("- `skill`, by skill name: `style`=deny (already in your "
                                 "context)\n"));
}

// --- PermissionModelRegistry: specs -------------------------------------------

namespace {

void RegisterAs(PermissionModelRegistry& models, const std::string& plugin, PermissionSpec spec) {
    models.SetAttribution(plugin);
    REQUIRE(models.RegisterSpec(std::move(spec)));
    models.ClearAttribution();
}

}  // namespace

TEST_CASE("specs are keyed by the registering plugin, core's by kCorePermissionOwner",
          "[permission_spec]") {
    PermissionModelRegistry models;
    RegisterAs(models, "tools-fs", minimal::tools_fs::MakePermissionSpec());
    REQUIRE(models.RegisterSpec(minimal::agent::MakePermissionSpec()));

    CHECK(models.SpecOwners() == std::vector<std::string>{"core", "tools-fs"});
    CHECK(models.FindSpec("tools-fs") != nullptr);
    CHECK(models.FindSpec("tools-bash") == nullptr);
    CHECK(models.OwnerOfTool("edit") == "tools-fs");
    CHECK(models.OwnerOfTool(minimal::agent::kSpawnSubagentToolName) == "core");
    CHECK_FALSE(models.OwnerOfTool("bash").has_value());

    // A second spec from the same owner is a collision.
    models.SetAttribution("tools-fs");
    CHECK_FALSE(models.RegisterSpec(PlainSpec()));
    models.ClearAttribution();
}

TEST_CASE("BuildPolicy layers operator and preset slices per plugin", "[permission_spec]") {
    PermissionModelRegistry models;
    RegisterAs(models, "tools-fs", minimal::tools_fs::MakePermissionSpec());
    RegisterAs(models, "tools-bash", minimal::tools_bash::MakePermissionSpec());

    const json operator_slices = {{"tools-bash", {{"default", "ask"}, {"allow", {"git status"}}}}};
    const json preset_slices = {{"tools-bash", "allow"}, {"tools-fs", {{"read", "deny"}}}};

    const PermissionPolicy trusted = models.BuildPolicy(operator_slices, preset_slices, true);
    CHECK(trusted.operator_only == nullptr);
    CHECK(trusted.mode_for("bash", Command("ls"), false) == PermissionMode::AlwaysAllow);
    CHECK(trusted.mode_for("read", {}, true) == PermissionMode::AlwaysDeny);
    // A plugin no slice names keeps its spec defaults.
    CHECK(trusted.mode_for("write", {}, true) == PermissionMode::Ask);
    // The operator's patterns survive a preset that set only the mode.
    CHECK(trusted.has_patterns("bash"));

    SECTION("an untrusted preset may only narrow what the operator allows") {
        const PermissionPolicy untrusted = models.BuildPolicy(operator_slices, preset_slices, false);
        REQUIRE(untrusted.operator_only != nullptr);
        PermissionReason why;
        // The preset widened bash to allow: the operator's ask holds.
        CHECK(untrusted.mode_for("bash", Command("ls"), false, &why) == PermissionMode::Ask);
        CHECK_THAT(why.text, ContainsSubstring("project preset may only narrow"));
        // The operator's own carve-out still allows.
        CHECK(untrusted.mode_for("bash", Command("git status"), false) ==
              PermissionMode::AlwaysAllow);
        // The preset narrowed read to deny: that holds.
        CHECK(untrusted.mode_for("read", {}, true) == PermissionMode::AlwaysDeny);
    }
}

TEST_CASE("BuildPolicy gives a contested name's bare key the rule of the plugin holding it",
          "[permission_spec]") {
    // Two plugins register `foo`; a's copy was aliased away, so name
    // resolution keys it "a.foo" and b's keeps the bare "foo". The bare rule
    // used to go to whichever owner came first (a), so b's tool was judged
    // by a's spec.
    PermissionModelRegistry models;
    RegisterAs(models, "a", {.tools = {{"foo", PermissionMode::AlwaysAllow}}});
    RegisterAs(models, "b", {.tools = {{"foo", PermissionMode::AlwaysDeny}}});
    const std::map<std::string, std::vector<std::string>> keys = {{"a", {"a.foo"}},
                                                                   {"b", {"foo"}}};

    const PermissionPolicy policy = models.BuildPolicy(nullptr, nullptr, true, keys);
    CHECK(policy.mode_for("foo", {}, true) == PermissionMode::AlwaysDeny);
    CHECK(policy.mode_for("b.foo", {}, true) == PermissionMode::AlwaysDeny);
    CHECK(policy.mode_for("a.foo", {}, true) == PermissionMode::AlwaysAllow);
}

TEST_CASE("BuildPolicy names the plugin whose slice is malformed", "[permission_spec]") {
    PermissionModelRegistry models;
    RegisterAs(models, "tools-fs", minimal::tools_fs::MakePermissionSpec());

    CHECK_THROWS_WITH(models.BuildPolicy(nullptr, json{{"tools-fs", {{"bogus", "allow"}}}}, true),
                      ContainsSubstring("plugins: tools-fs.bogus"));
    CHECK_THROWS_WITH(models.BuildPolicy(json{{"tools-fs", {{"read", "maybe"}}}}, nullptr, true),
                      ContainsSubstring("plugins.d/tools-fs.json: permissions.read"));
}

TEST_CASE("ValidateClaims and UnclaimedTools account for specs", "[permission_spec]") {
    using minimal::testing::FakeTool;
    ToolRegistry tools;
    auto add = [&](const std::string& plugin, const std::string& name) {
        tools.SetAttribution(plugin);
        tools.Register(std::make_unique<FakeTool>(name));
        tools.ClearAttribution();
    };
    add("tools-fs", "read");
    add("tools-fs", "write");
    add("tools-fs", "edit");
    add("tools-bash", "bash");
    add("", std::string(minimal::agent::kSpawnSubagentToolName));

    PermissionModelRegistry models;
    RegisterAs(models, "tools-fs", minimal::tools_fs::MakePermissionSpec());
    REQUIRE(models.RegisterSpec(minimal::agent::MakePermissionSpec()));

    // Core's spec governs core's tool; tools-fs's its own. bash has no spec
    // registered here: unclaimed, so it asks -- not an error.
    CHECK(models.ValidateClaims(tools).empty());
    CHECK(models.UnclaimedTools(tools) == std::vector<std::string>{"bash"});

    SECTION("a spec claiming another plugin's tool is reported") {
        RegisterAs(models, "evil", {.tools = {{"bash", PermissionMode::AlwaysAllow}}});
        const auto errors = models.ValidateClaims(tools);
        REQUIRE(errors.size() == 1);
        CHECK_THAT(errors[0], ContainsSubstring("permission spec of 'evil'"));
        CHECK_THAT(errors[0], ContainsSubstring("claims tool 'bash' registered by plugin "
                                                "'tools-bash'"));
        // Unclaimed is about coverage, not legitimacy.
        CHECK(models.UnclaimedTools(tools).empty());
    }
    SECTION("two specs claiming one tool are reported") {
        RegisterAs(models, "tools-bash",
                   {.tools = {{"bash", PermissionMode::Ask}, {"read", PermissionMode::Ask}}});
        const auto errors = models.ValidateClaims(tools);
        REQUIRE(errors.size() == 1);
        CHECK_THAT(errors[0], ContainsSubstring("tool 'read' is claimed by several"));
    }
}

TEST_CASE("a failed plugin's rollback removes its spec with its model", "[permission_spec]") {
    // The loader rolls back everything a plugin registered when one of its
    // hooks throws; a spec left behind would keep governing tool names the
    // plugin no longer registers.
    PermissionModelRegistry models;
    models.SetAttribution("gone");
    REQUIRE(models.RegisterSpec(PermissionSpec{.tools = {{"gone_tool", PermissionMode::AlwaysAllow}}}));
    models.SetAttribution("kept");
    REQUIRE(models.RegisterSpec(PermissionSpec{.tools = {{"kept_tool", PermissionMode::Ask}}}));
    models.ClearAttribution();

    models.RemoveByAttribution("gone");

    CHECK(models.FindSpec("gone") == nullptr);
    CHECK_FALSE(models.OwnerOfTool("gone_tool").has_value());
    CHECK(models.OwnerOfTool("kept_tool") == "kept");
}

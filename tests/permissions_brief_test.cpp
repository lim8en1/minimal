#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/context_contributor.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_model_util.hpp"
#include "minimal/tools/permission_spec.hpp"
#include "permissions_brief.hpp"
#include "tools-bash/permission.hpp"
#include "tools-fs/permission.hpp"

// The permissions-brief plugin's wording of a session's rules: the lines
// core's structured rules (PermissionPolicy, ModelRules) become, and the
// notes a listed rule's plugin adds through its spec (BriefNote).

using namespace minimal;
using namespace minimal::tools;
using Catch::Matchers::ContainsSubstring;
using json = nlohmann::json;

namespace {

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

// tools-bash's and tools-fs's specs resolved over one preset slice each.
PermissionPolicy BashAndFs(const json& bash_slice, const json& fs_slice) {
    const PermissionSpec bash = minimal::tools_bash::MakePermissionSpec();
    const PermissionSpec fs = minimal::tools_fs::MakePermissionSpec();
    const StandardSlice from_bash = ParseStandardSlice(bash, bash_slice, "preset");
    const StandardSlice from_fs = ParseStandardSlice(fs, fs_slice, "preset");
    PermissionPolicy policy;
    policy.tools = ResolveSpec(bash, "tools-bash", nullptr, &from_bash);
    policy.tools.merge(ResolveSpec(fs, "tools-fs", nullptr, &from_fs));
    return policy;
}

const ModelRules kSkills{"`skill`, by skill name", {{"`review`", PermissionMode::AlwaysAllow, {}}}};
const ModelRules kWeb{"web_fetch and web_search, by host",
                      {{"`*`", PermissionMode::Ask, {}},
                       {"`evil.example`", PermissionMode::AlwaysDeny, {}}}};
const ModelRules kPreloaded{"`skill`, by skill name",
                            {{"`style`", PermissionMode::AlwaysDeny, "already in your context"}}};
const ModelRules kGlobs{"", {{"`mcp__gh__*`", PermissionMode::AlwaysDeny, {}}}};
const std::vector<std::string> kAllKeys{"bash", "bash_redirect", "read", "write", "edit", "nobody"};

}  // namespace

// --- The text, whole ----------------------------------------------------------
//
// The model reads these verbatim. They were captured from core's renderer
// before the wording moved into this plugin and the shell paragraphs into
// tools-bash's spec; a change here is a change to every session's prompt.

TEST_CASE("the brief's text for allow-only rules, whole", "[permissions_brief]") {
    const auto policy = BashAndFs(
        json{{"default", "deny"}, {"allow", {"git log *"}}, {"deny", {"git log *--output*"}},
             {"bash_redirect", {{"allow", {"**/out/**"}}}}},
        json{{"write", {{"default", "deny"}, {"allow", {"**/reviews/**"}}}}});
    CHECK(permissions_brief::DescribeAllowOnly(policy, kAllKeys, {kSkills, kWeb, kGlobs}, false) ==
          R"brief(No one can answer a permission prompt in this session, so every tool call is allowed or denied by the rules below. A denied call stays denied however it is rephrased: work within these rules, or say what they keep you from doing.

- `bash`: only commands matching `git log *`, never `git log *--output*`
- `bash_redirect`: only paths matching `**/out/**`, never `**/.env`, `**/.env.*`; outside the project: denied
- `edit`: denied; outside the project: denied
- `nobody`: denied
- `read`: allowed, except paths matching `**/.env`, `**/.env.*`; outside the project: denied
- `write`: only paths matching `**/reviews/**`, never `**/.env`, `**/.env.*`; outside the project: denied

In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches (`*` matches anything; the most specific name wins).
- `skill`, by skill name: `review`=allow (ask counts as denied)
- web_fetch and web_search, by host: `*`=ask, `evil.example`=deny (ask counts as denied)
- `mcp__gh__*`=deny (ask counts as denied)

A shell command is allowed only when every command in it is: each part of a pipeline or of a `&&`, `||` or `;` list, and each `$(...)` or backtick substitution (backticks inside double quotes included). A variable set in front of a command (`VAR=x cmd`) is part of that command, so `VAR=x git diff` does not match `git diff *`, and `export VAR=x` is a command of its own. A redirect into a file (any `>` form) and a file `sort`, `uniq` or `find` writes (`sort -o f`, find's `-delete`) are writes: the path must also be allowed by the shell's redirect rule above. A filter on a pipe that reads and writes no file and takes only short options (`| grep x`, `| head -n 20`, `| wc -l`, `| sort -r`, `| uniq`, `| cut ...`) needs no pattern. A file given to `cat`, `grep`, `head`, `tail`, `wc`, `ls`, `find`, `sort`, `uniq` or `cut`, or read with `< f`, is a read: its path must also be allowed by the shell's read rule above (for `grep -r`, the directory it is given; `~/x` given to one is in the home directory). A write to a path the shell computes (`> $OUT`, `> ~/x`) is judged by the redirect rule as one outside the project; a read from one (`cat "$F"`) is refused only where reads outside the project are. A command that cannot be read in full (`eval`, a command held in a variable, a brace word like `{a,b}`) matches no allowed pattern.

Outside the project, a tool that only reads may still read where this session's own skills and memory are kept; its patterns still apply there.
)brief");
    // No shell offered: no shell paragraph; narrowed: the caveat.
    CHECK(permissions_brief::DescribeAllowOnly(policy, {"read"}, {}, true) ==
          R"brief(No one can answer a permission prompt in this session, so every tool call is allowed or denied by the rules below. A denied call stays denied however it is rephrased: work within these rules, or say what they keep you from doing.

- `read`: allowed, except paths matching `**/.env`, `**/.env.*`; outside the project: denied

Outside the project, a tool that only reads may still read where this session's own skills and memory are kept; its patterns still apply there.

Rules set above this session may deny more than these say.
)brief");
    // The redirect rule alone does not carry the shell's note.
    CHECK(permissions_brief::DescribeAllowOnly(policy, {"bash_redirect", "read"}, {}, false) ==
          R"brief(No one can answer a permission prompt in this session, so every tool call is allowed or denied by the rules below. A denied call stays denied however it is rephrased: work within these rules, or say what they keep you from doing.

- `bash_redirect`: only paths matching `**/out/**`, never `**/.env`, `**/.env.*`; outside the project: denied
- `read`: allowed, except paths matching `**/.env`, `**/.env.*`; outside the project: denied

Outside the project, a tool that only reads may still read where this session's own skills and memory are kept; its patterns still apply there.
)brief");
}

TEST_CASE("the brief's text for denied rules, whole", "[permissions_brief]") {
    const auto policy =
        BashAndFs(json{{"default", "ask"}, {"deny", {"git push *"}}},
                  json{{"write", {{"default", "deny"}, {"allow", {"**/reviews/**"}}}}});
    CHECK(permissions_brief::DescribeDenied(policy, kAllKeys, {kSkills, kWeb, kPreloaded}, true) ==
          R"brief(These tool calls are denied by rule, and no prompt can approve them: a denied call stays denied however it is rephrased. Work within them, or say what they keep you from doing. Calls not listed may run or be put to the user.

- `bash`: commands matching `git push *`
- `bash_redirect`: paths matching `**/.env`, `**/.env.*`
- `edit`: paths matching `**/.env`, `**/.env.*`
- `read`: paths matching `**/.env`, `**/.env.*`
- `write`: denied, except paths matching `**/reviews/**` (never `**/.env`, `**/.env.*`)

In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches (`*` matches anything; the most specific name wins).
- web_fetch and web_search, by host: `*`=ask, `evil.example`=deny
- `skill`, by skill name: `style`=deny (already in your context)

Shell rules are checked against each command in a pipeline or a `&&`, `||` or `;` list and each `$(...)` or backtick substitution: a denied pattern on any part denies the whole command, and an exception holds only when every part matches it.

Rules set above this session may deny more than these say.
)brief");
    CHECK(permissions_brief::DescribeDenied(policy, {"nobody"}, {kSkills, kPreloaded}, false) ==
          R"brief(These tool calls are denied by rule, and no prompt can approve them: a denied call stays denied however it is rephrased. Work within them, or say what they keep you from doing. Calls not listed may run or be put to the user.

In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches (`*` matches anything; the most specific name wins).
- `skill`, by skill name: `style`=deny (already in your context)
)brief");
}

TEST_CASE("the brief's text for mixed rules, whole", "[permissions_brief]") {
    // One rule set of every shape -- a denying mode with allow, ask and deny
    // patterns, an allowing one, an asking one, a refining rule that follows
    // its sibling's deny -- in both run modes.
    const auto policy = BashAndFs(
        json{{"default", "deny"}, {"allow", {"ls *"}}, {"ask", {"git *"}}, {"deny", {"rm *"}}},
        json{{"default", "allow"}, {"write", {{"default", "ask"}}}});
    CHECK(permissions_brief::DescribeAllowOnly(policy, kAllKeys, {kWeb, kGlobs}, true) ==
          R"brief(No one can answer a permission prompt in this session, so every tool call is allowed or denied by the rules below. A denied call stays denied however it is rephrased: work within these rules, or say what they keep you from doing.

- `bash`: only commands matching `ls *`, never `git *`, `rm *`
- `bash_redirect`: denied; outside the project: denied
- `edit`: allowed, except paths matching `**/.env`, `**/.env.*`; outside the project: denied
- `nobody`: denied
- `read`: allowed, except paths matching `**/.env`, `**/.env.*`; outside the project: denied
- `write`: denied; outside the project: denied

In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches (`*` matches anything; the most specific name wins).
- web_fetch and web_search, by host: `*`=ask, `evil.example`=deny (ask counts as denied)
- `mcp__gh__*`=deny (ask counts as denied)

A shell command is allowed only when every command in it is: each part of a pipeline or of a `&&`, `||` or `;` list, and each `$(...)` or backtick substitution (backticks inside double quotes included). A variable set in front of a command (`VAR=x cmd`) is part of that command, so `VAR=x git diff` does not match `git diff *`, and `export VAR=x` is a command of its own. A redirect into a file (any `>` form) and a file `sort`, `uniq` or `find` writes (`sort -o f`, find's `-delete`) are writes: the path must also be allowed by the shell's redirect rule above. A filter on a pipe that reads and writes no file and takes only short options (`| grep x`, `| head -n 20`, `| wc -l`, `| sort -r`, `| uniq`, `| cut ...`) needs no pattern. A file given to `cat`, `grep`, `head`, `tail`, `wc`, `ls`, `find`, `sort`, `uniq` or `cut`, or read with `< f`, is a read: its path must also be allowed by the shell's read rule above (for `grep -r`, the directory it is given; `~/x` given to one is in the home directory). A write to a path the shell computes (`> $OUT`, `> ~/x`) is judged by the redirect rule as one outside the project; a read from one (`cat "$F"`) is refused only where reads outside the project are. A command that cannot be read in full (`eval`, a command held in a variable, a brace word like `{a,b}`) matches no allowed pattern.

Outside the project, a tool that only reads may still read where this session's own skills and memory are kept; its patterns still apply there.

Rules set above this session may deny more than these say.
)brief");
    CHECK(permissions_brief::DescribeDenied(policy, kAllKeys, {kWeb, kGlobs}, false) ==
          R"brief(These tool calls are denied by rule, and no prompt can approve them: a denied call stays denied however it is rephrased. Work within them, or say what they keep you from doing. Calls not listed may run or be put to the user.

- `bash`: denied, except commands matching `ls *`, `git *` (never `rm *`)
- `bash_redirect`: denied; outside the project: denied
- `edit`: paths matching `**/.env`, `**/.env.*`
- `read`: paths matching `**/.env`, `**/.env.*`
- `write`: paths matching `**/.env`, `**/.env.*`

In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches (`*` matches anything; the most specific name wins).
- web_fetch and web_search, by host: `*`=ask, `evil.example`=deny
- `mcp__gh__*`=deny

Shell rules are checked against each command in a pipeline or a `&&`, `||` or `;` list and each `$(...)` or backtick substitution: a denied pattern on any part denies the whole command, and an exception holds only when every part matches it.
)brief");
    // The shell is listed only for what it denies: here nothing, so no note.
    CHECK(permissions_brief::DescribeDenied(policy, {"read", "bash_redirect"}, {}, false) ==
          R"brief(These tool calls are denied by rule, and no prompt can approve them: a denied call stays denied however it is rephrased. Work within them, or say what they keep you from doing. Calls not listed may run or be put to the user.

- `bash_redirect`: denied; outside the project: denied
- `read`: paths matching `**/.env`, `**/.env.*`
)brief");
}

// --- Brief notes ---------------------------------------------------------------

TEST_CASE("a rule's brief note is its plugin's, said once where the rule is listed",
          "[permissions_brief]") {
    // A command-line tool of another plugin is staged as bash is, but the
    // shell's paragraphs are tools-bash's account of its own parser: a spec
    // that writes no note gets none.
    const PermissionSpec runner{
        .tools = {{"run", PermissionMode::AlwaysDeny, PatternSubjectKind::kCommand}}};
    PermissionPolicy policy;
    policy.tools = ResolveSpec(runner, "runner", nullptr, nullptr);
    REQUIRE(policy.tools.at("run").staged);
    const std::string allow_only = permissions_brief::DescribeAllowOnly(policy, {"run"}, {}, false);
    CHECK_THAT(allow_only, ContainsSubstring("- `run`: denied\n"));
    CHECK_THAT(allow_only, !ContainsSubstring("substitution"));
    const std::string denied = permissions_brief::DescribeDenied(policy, {"run"}, {}, false);
    CHECK_THAT(denied, ContainsSubstring("- `run`: denied\n"));
    CHECK_THAT(denied, !ContainsSubstring("substitution"));

    // Any rule may carry one, staged or not; two listed rules with the same
    // note say it once, after the lines, in the register of the brief.
    const BriefNote note{.allow_only = "Queries are read whole.",
                         .denied = "A denied query stays denied."};
    PermissionSpec query{.tools = {{"query", PermissionMode::AlwaysAllow},
                                   {"admin", PermissionMode::AlwaysDeny},
                                   {"drop", PermissionMode::AlwaysDeny}}};
    for (auto& tool : query.tools) tool.brief_note = note;
    policy.tools = ResolveSpec(query, "db", nullptr, nullptr);
    CHECK(permissions_brief::DescribeAllowOnly(policy, {"query", "admin"}, {}, false) ==
          "No one can answer a permission prompt in this session, so every tool call is allowed "
          "or denied by the rules below. A denied call stays denied however it is rephrased: "
          "work within these rules, or say what they keep you from doing.\n\n"
          "- `admin`: denied\n- `query`: allowed\n\nQueries are read whole.\n");
    // Denied: only a listed rule's note -- `query` denies nothing -- and
    // once for the two that do.
    CHECK(permissions_brief::DescribeDenied(policy, {"query"}, {}, false).empty());
    const std::string denied_two =
        permissions_brief::DescribeDenied(policy, {"query", "admin", "drop"}, {}, false);
    CHECK_THAT(denied_two, ContainsSubstring("- `admin`: denied\n- `drop`: denied\n\n"
                                             "A denied query stays denied.\n"));
    CHECK(denied_two.find("A denied query") == denied_two.rfind("A denied query"));
}

TEST_CASE("the shell's allow-only note holds for an allowing rule too", "[permissions_brief]") {
    // Regression: the note said every command must match an allowed pattern,
    // false for an allowing bash rule with only denies; it now says how a
    // line is judged, whatever the mode, and keeps the redirect and read
    // rules' part.
    const auto allowing = BashAndFs(json{{"default", "allow"}, {"deny", {"git push *"}}}, nullptr);
    const std::string allowed = permissions_brief::DescribeAllowOnly(allowing, {"bash"}, {}, false);
    CHECK_THAT(allowed, ContainsSubstring("- `bash`: allowed, except"));
    CHECK_THAT(allowed, !ContainsSubstring("matches an allowed pattern"));
    CHECK_THAT(allowed, ContainsSubstring("allowed by the shell's redirect rule"));
}

TEST_CASE("the read-root note comes only where the call rule would allow the read",
          "[permissions_brief]") {
    // A denied call stays denied in a read root: no note promising a read.
    const auto denied = BashAndFs(json::object(), json{{"read", {{"default", "deny"}}}});
    CHECK_THAT(permissions_brief::DescribeAllowOnly(denied, {"read"}, {}, false),
               !ContainsSubstring("skills and memory"));
    CHECK_THAT(permissions_brief::DescribeDenied(denied, {"read"}, {}, false),
               !ContainsSubstring("skills and memory"));
    const auto outside = BashAndFs(json::object(), json{{"read", {{"out_of_workdir", {{"default", "deny"}}}}}});
    CHECK_THAT(permissions_brief::DescribeDenied(outside, {"read"}, {}, false),
               ContainsSubstring("skills and memory"));

    // An asking default with an allow pattern lets the read through: the
    // note holds for it too.
    const auto patterned = BashAndFs(
        json::object(),
        json{{"read", {{"default", "ask"}, {"allow", {"**"}}, {"out_of_workdir", {{"default", "deny"}}}}}});
    CHECK_THAT(permissions_brief::DescribeAllowOnly(patterned, {"read"}, {}, false),
               ContainsSubstring("skills and memory"));
    const auto denying = BashAndFs(
        json::object(),
        json{{"read", {{"default", "deny"}, {"allow", {"**"}}, {"out_of_workdir", {{"default", "deny"}}}}}});
    CHECK_THAT(permissions_brief::DescribeDenied(denying, {"read"}, {}, false),
               ContainsSubstring("skills and memory"));
}

TEST_CASE("an allow-only brief with nothing to list is empty", "[permissions_brief]") {
    CHECK(permissions_brief::DescribeAllowOnly(PermissionPolicy{}, {}, {}, false).empty());
}

// --- The contributor -------------------------------------------------------------

namespace {

// A model claiming `fetch`, whose line denies one host.
class HostModel final : public PermissionModel {
public:
    bool Claims(std::string_view key) const override { return key == "fetch"; }
    PermissionLayer BuildLayer(const json&, const json&, bool) const override {
        return std::make_shared<int>(0);
    }
    PermissionAnswer Resolve(const PermissionQuery&) const override { return {}; }
    ModelRules DescribeForModel(const void*) const override { return kWeb; }
};

}  // namespace

TEST_CASE("the brief's section is the run mode's text over core's split of the rules",
          "[permissions_brief]") {
    const auto policy = BashAndFs(json{{"default", "ask"}, {"deny", {"git push *"}}}, nullptr);
    const auto model = std::make_shared<HostModel>();
    const PermissionModels models{{"web", model, model->BuildLayer(nullptr, nullptr, true)}};
    // Core's part: which keys spec rules describe, and each claimant's
    // structured line, once however many of its keys are offered.
    const ModelFacingRules split = RulesForModel(models, {"bash", "fetch", "read", "fetch"});
    CHECK(split.spec_keys == std::vector<std::string>{"bash", "read"});
    REQUIRE(split.model_rules.size() == 1);
    CHECK(split.model_rules.front().scope == kWeb.scope);

    const auto contributor = permissions_brief::MakePermissionsBriefContributor();
    agent::ContextRequest request;
    request.permission_policy = &policy;
    request.permission_models = &models;
    request.tool_keys = {"bash", "fetch", "read"};
    for (const auto mode : {PermissionRunMode::AllowOnly, PermissionRunMode::Normal}) {
        request.run_mode = mode;
        const auto section = contributor->Contribute(request);
        REQUIRE(section.has_value());
        CHECK(section->title == "Permissions");
        const std::string expected =
            mode == PermissionRunMode::AllowOnly
                ? permissions_brief::DescribeAllowOnly(policy, split.spec_keys,
                                                       split.model_rules, false)
                : permissions_brief::DescribeDenied(policy, split.spec_keys, split.model_rules,
                                                    false);
        CHECK(section->body == expected);
        CHECK_THAT(section->body, ContainsSubstring("`evil.example`=deny"));
        CHECK_THAT(section->body, !ContainsSubstring("- `fetch`"));  // the model's line says it
    }

    // Nothing denied outside allow-only: no section at all.
    const PermissionPolicy open;
    request.permission_policy = &open;
    request.permission_models = nullptr;
    request.run_mode = PermissionRunMode::Normal;
    CHECK_FALSE(contributor->Contribute(request).has_value());
    const PermissionModels none;
    request.permission_models = &none;
    request.tool_keys = {"bash"};
    CHECK_FALSE(contributor->Contribute(request).has_value());
}

namespace {

// A model claiming `spawn` whose rules list nothing.
class SilentModel final : public PermissionModel {
public:
    bool Claims(std::string_view key) const override { return key == "spawn"; }
    PermissionLayer BuildLayer(const json&, const json&, bool) const override {
        return std::make_shared<int>(0);
    }
    PermissionAnswer Resolve(const PermissionQuery&) const override { return {}; }
    ModelRules DescribeForModel(const void*) const override { return {}; }
};

}  // namespace

TEST_CASE("a claimed tool whose rules list nothing still gets an allow-only line",
          "[permissions_brief]") {
    // Regression: the intro says every call is covered below, and the tool
    // had no line at all.
    const auto model = std::make_shared<SilentModel>();
    const PermissionModels models{{"spawner", model, model->BuildLayer(nullptr, nullptr, true)}};
    const ModelFacingRules split = RulesForModel(models, {"spawn", "read", "spawn"});
    CHECK(split.model_rules.empty());
    CHECK(split.undescribed_keys == std::vector<std::string>{"spawn", "spawn"});

    const auto policy = BashAndFs(json::object(), nullptr);
    const auto contributor = permissions_brief::MakePermissionsBriefContributor();
    agent::ContextRequest request;
    request.permission_policy = &policy;
    request.permission_models = &models;
    request.tool_keys = {"spawn", "read"};
    request.run_mode = PermissionRunMode::AllowOnly;
    const auto section = contributor->Contribute(request);
    REQUIRE(section.has_value());
    CHECK_THAT(section->body, ContainsSubstring("- `spawn`: decided per call"));
    CHECK(section->body.find("- `spawn`") == section->body.rfind("- `spawn`"));
}

// --- The wording against the gate -------------------------------------------------

TEST_CASE("the allow-only section says what the rules decide", "[permissions_brief]") {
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
        permissions_brief::DescribeAllowOnly(policy, {"bash", "read", "write", "edit", "nobody"}, {skills}, false);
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
    CHECK_THAT(permissions_brief::DescribeAllowOnly(policy, {"read"}, {}, true),
               !ContainsSubstring("substitution") && ContainsSubstring("may deny more"));
}

TEST_CASE("the denied section lists only what no prompt can approve", "[permissions_brief]") {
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
    const std::string text = permissions_brief::DescribeDenied(policy, {"bash", "read", "write", "nobody"},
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
    CHECK(permissions_brief::DescribeDenied(open, {"bash"}, {skills}, false).empty());
    CHECK_THAT(permissions_brief::DescribeDenied(open, {"bash"}, {preloaded}, false),
               ContainsSubstring("- `skill`, by skill name: `style`=deny (already in your "
                                 "context)\n"));
}

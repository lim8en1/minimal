#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "../../plugins/server/commands-md/commands_md.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "commands_core_fixture.hpp"

using namespace minimal;
using namespace minimal::commands_md;

namespace {

// RAII env override, matching commands_test.cpp's convention.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) { had_old_ = true; old_ = old; }
        ::setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (had_old_) ::setenv(name_.c_str(), old_.c_str(), 1);
        else ::unsetenv(name_.c_str());
    }
private:
    std::string name_;
    bool had_old_ = false;
    std::string old_;
};

// Writes one command file (parent directories included) and loads everything
// under dir as commands. Trusted by default -- these tests exercise
// parsing/rendering/execution, not the untrusted-confirmation gate, which has
// its own dedicated tests below.
std::vector<std::unique_ptr<commands::Command>> WriteAndLoad(
    const std::filesystem::path& dir, const std::filesystem::path& relative,
    const std::string& contents, bool trusted = true) {
    const auto path = dir / relative;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << contents;
    return LoadCommands({{dir, trusted}});
}

const commands::Command* Find(const std::vector<std::unique_ptr<commands::Command>>& commands,
                              const std::string& name) {
    for (const auto& command : commands) {
        if (command->Name() == name) return command.get();
    }
    return nullptr;
}

// Runs one command through the real dispatcher over the commands-core fixture's
// fake session (records SubmitTurn; answers confirmations with `answer`).
commands::CommandResult DispatchOne(commands::CommandRegistry& registry,
                                    testing::CommandFixture& fixture, const std::string& name,
                                    std::vector<std::string> positional,
                                    const std::string& answer = "submit") {
    fixture.confirmations.answer = answer;
    commands::CommandArgs args;
    args.positional = std::move(positional);
    commands::CommandContext context(&fixture, fixture.registry_presets_for_test(),
                                     fixture.confirmations, common::DefaultLogger());
    return commands::Dispatch(registry, name, args, context, /*busy=*/false);
}

}  // namespace

// --- parsing --------------------------------------------------------------------

TEST_CASE("ParseCommandFile: frontmatter sources decode; run and sh are exclusive",
          "[commands_md]") {
    testing::TempDir dir;
    auto commands = WriteAndLoad(
        dir.path(), "deploy.md",
        "---\n"
        "description: Deploy the thing\n"
        "args: [env]\n"
        "sources:\n"
        "  branch:\n"
        "    run: [\"/usr/bin/git\", \"branch\", \"--show-current\"]\n"
        "  summary:\n"
        "    sh: \"make summary\"\n"
        "    output: {type: json, fields: [plan]}\n"
        "    timeout: 30\n"
        "    output_cap: {max: 1000, on_exceed: fail}\n"
        "---\n"
        "Deploy {{ env }} from {{ branch }} per {{ output.summary.plan }}.\n");
    const auto* command = Find(commands, "deploy");
    REQUIRE(command != nullptr);
    CHECK(command->Summary() == "Deploy the thing");
    CHECK(std::string(command->Usage()) == "/deploy <env>");
}

TEST_CASE("ParseCommandFile: a frontmatter key it does not read refuses the file, by name",
          "[commands_md][regression]") {
    // An ignored key is a setting its author believes applies: a typo, or
    // another tool's -- Claude Code's allowed-tools reads as a tool grant
    // this command does not have.
    testing::TempDir dir;
    auto parse = [&dir](const std::string& name, const std::string& contents) {
        std::ofstream(dir.path() / name) << contents;
        return ParseCommandFile(dir.path() / name, /*trusted=*/true);
    };
    const auto refused = [&](const std::string& name, const std::string& contents,
                             const std::string& key) {
        try {
            (void)parse(name, contents);
        } catch (const std::runtime_error& error) {
            const std::string what = error.what();
            CHECK(what.find("'" + key + "'") != std::string::npos);
            CHECK(what.find(name) != std::string::npos);   // the file, by its path
            return true;
        }
        return false;
    };
    CHECK(refused("claude.md", "---\nallowed-tools: Bash(git:*)\n---\nGo.\n", "allowed-tools"));
    CHECK(refused("hint.md", "---\nargument-hint: <file>\n---\nGo.\n", "argument-hint"));
    CHECK(refused("typo.md", "---\ndescripton: x\n---\nGo.\n", "descripton"));
    CHECK(refused("source.md", "---\nsources:\n  s:\n    sh: \"true\"\n    timout: 5\n---\n{{ s }}\n",
                  "timout"));
    // A key that is not a name is named as written, not a conversion error.
    CHECK(refused("complex.md", "---\n? [a, b]\n: x\n---\nGo.\n", "[a, b]"));
    // LoadCommands skips it like any malformed file; the rest load.
    CHECK(LoadCommands({{dir.path(), true}}).empty());

    // Every key it reads, at both levels, loads.
    const auto spec = parse("all.md",
                            "---\ndescription: d\nargs: [a]\noptional: [b]\nmodel: p/m\n"
                            "agent: helper\nsources:\n  s:\n    sh: \"echo\"\n"
                            "    output: {type: text}\n    timeout: 5\n"
                            "    output_cap: {max: 10, on_exceed: fail}\n  r:\n"
                            "    run: [\"/bin/echo\"]\n---\n{{ a }} {{ s }} {{ r }}\n");
    CHECK(spec.summary == "d");
}

TEST_CASE("ParseCommandFile: declaring run and sh together throws, and so does a bad mode",
          "[commands_md]") {
    // Direct ParseCommandFile calls: LoadCommands catches and skips by design.
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path());
    auto write = [&dir](const std::string& name, const std::string& contents) {
        std::ofstream(dir.path() / name) << contents;
        return ParseCommandFile(dir.path() / name, /*trusted=*/true);
    };
    CHECK_THROWS_AS(write("bad.md",
                          "---\nsources:\n  x:\n    run: [\"a\"]\n    sh: \"a\"\n---\nb\n"),
                    std::runtime_error);
    CHECK_THROWS_AS(write("bad2.md",
                          "---\nsources:\n  x:\n    run: [\"a\"]\n"
                          "    output: {type: yaml}\n---\nb\n"),
                    std::runtime_error);
    CHECK_THROWS_AS(write("bad3.md", "---\nargs: 42\n---\nb\n"), std::runtime_error);
}

TEST_CASE("ParseCommandFile: frontmatter that is not a map, or a wrongly typed field, is "
          "refused",
          "[commands_md][regression]") {
    // A list or scalar frontmatter once loaded with every declaration
    // dropped; a repeated key kept only its first value; a field of the
    // wrong type vanished or read as yaml-cpp's bare "bad conversion".
    testing::TempDir dir;
    const auto message = [&dir](const std::string& name, const std::string& contents) {
        std::ofstream(dir.path() / name) << contents;
        try {
            (void)ParseCommandFile(dir.path() / name, /*trusted=*/true);
        } catch (const std::runtime_error& error) {
            return std::string(error.what());
        }
        return std::string();
    };
    using Catch::Matchers::ContainsSubstring;
    CHECK_THAT(message("list.md", "---\n- description: x\n- args: [a]\n---\nGo.\n"),
               ContainsSubstring("must be a map"));
    CHECK_THAT(message("scalar.md", "---\njust text\n---\nGo.\n"),
               ContainsSubstring("must be a map"));
    CHECK_THAT(message("twice.md", "---\nmodel: p/a\nmodel: p/b\n---\nGo.\n"),
               ContainsSubstring("more than once"));
    CHECK_THAT(message("desc.md", "---\ndescription: [a, b]\n---\nGo.\n"),
               ContainsSubstring("'description' must be a single value"));
    CHECK_THAT(message("item.md", "---\nargs: [{a: b}]\n---\nGo.\n"),
               ContainsSubstring("args must be a list of single values"));
    CHECK_THAT(message("shlist.md", "---\nsources:\n  s: {sh: [a]}\n---\n{{ s }}\n"),
               ContainsSubstring("must be a single value"));
    CHECK_THAT(message("outkey.md",
                       "---\nsources:\n  s: {sh: \"echo\", output: {type: json, feilds: [a]}}\n"
                       "---\n{{ s }}\n"),
               ContainsSubstring("'feilds'"));
    CHECK_THAT(message("textfields.md",
                       "---\nsources:\n  s: {sh: \"echo\", output: {type: text, fields: [a]}}\n"
                       "---\n{{ s }}\n"),
               ContainsSubstring("json output only"));
    // A number is no name a template reads: positions are `positional`.
    CHECK_THAT(message("ten.md", "---\nargs: [\"10\"]\n---\n{{ positional.9 }}\n"),
               ContainsSubstring("must start with a letter or '_'"));
    CHECK_THAT(message("captwice.md",
                       "---\nsources:\n  s:\n    sh: \"echo\"\n    output_cap: {max: 5, max: 9}\n"
                       "---\n{{ s }}\n"),
               ContainsSubstring("output_cap.max is given more than once"));
    // An empty frontmatter, or an empty description, still loads.
    CHECK(message("empty.md", "---\n---\nGo.\n").empty());
    CHECK(message("blank.md", "---\ndescription:\n---\nGo.\n").empty());
}

TEST_CASE("ParseCommandFile: a source sharing a name with a declared argument throws",
          "[commands_md]") {
    // Regression: a source's output lands in the render map under its own
    // name, the same map a typed positional argument is bound into under
    // theirs -- so `args: [query]` plus `sources: {query: {...}}` silently
    // rendered the generator's stdout in {query} instead of what the user
    // typed, with no error or warning.
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path());
    auto write = [&dir](const std::string& name, const std::string& contents) {
        std::ofstream(dir.path() / name) << contents;
        return ParseCommandFile(dir.path() / name, /*trusted=*/true);
    };
    CHECK_THROWS_AS(
        write("required.md",
              "---\nargs: [query]\nsources:\n  query:\n    run: [\"echo\", \"x\"]\n---\n{{ query }}\n"),
        std::runtime_error);
    CHECK_THROWS_AS(
        write("optional.md",
              "---\noptional: [query]\nsources:\n  query:\n    run: [\"echo\", \"x\"]\n---\n{{ query }}\n"),
        std::runtime_error);
    // A source name that does NOT collide is unaffected.
    CHECK_NOTHROW(write(
        "ok.md",
        "---\nargs: [query]\nsources:\n  results:\n    run: [\"echo\", \"x\"]\n---\n{{ query }} {{ results }}\n"));
}

TEST_CASE("ParseCommandFile: per-turn model/agent frontmatter is carried, malformed model "
          "throws",
          "[commands_md][compat]") {
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path());
    auto write = [&dir](const std::string& name, const std::string& contents) {
        std::ofstream(dir.path() / name) << contents;
        return ParseCommandFile(dir.path() / name, /*trusted=*/true);
    };

    const auto good = write("good.md", "---\nmodel: cheap/m1\nagent: plan\n---\nbody\n");
    REQUIRE(good.model == "cheap/m1");
    REQUIRE(good.agent == "plan");

    // A model that cannot be a "<provider>/<model>" ref is a broken file: it
    // must not load as a command that fails at invocation with a mystery.
    CHECK_THROWS_AS(write("bad-model.md", "---\nmodel: noslash\n---\nbody\n"),
                    std::runtime_error);

    // Absent fields stay empty -- the overwhelmingly common shape.
    const auto plain = write("plain.md", "---\ndescription: d\n---\nbody\n");
    CHECK(plain.model.empty());
    CHECK(plain.agent.empty());
}

TEST_CASE("commands-md: frontmatter model/agent ride the per-turn submission",
          "[commands_md][compat]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "cheap.md",
                                 "---\nmodel: other/m1\nagent: planner\n---\nRun cheap\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "cheap", {});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns()[0] == "Run cheap\n");
    // The overrides reached the submission; the sticky session state was
    // never consulted on this path.
    REQUIRE(fixture.submitted_override_models().size() == 1);
    CHECK(fixture.submitted_override_models()[0] == "other/m1");
    CHECK(fixture.submitted_override_agents()[0] == "planner");
}

TEST_CASE("ParseCommandFile: $ARGUMENTS is a load error naming {{ args }}", "[commands_md]") {
    // Left in a file, it would reach the model as the literal word: the
    // command would run without the argument it was written for.
    testing::TempDir dir;
    std::ofstream(dir.path() / "review.md") << "Review $ARGUMENTS.\n";
    CHECK_THROWS_WITH(ParseCommandFile(dir.path() / "review.md", true),
                      Catch::Matchers::ContainsSubstring("write {{ args }}") &&
                          Catch::Matchers::ContainsSubstring("--migrate-config"));
    // A whole token only: a longer word was never the argument list.
    std::ofstream(dir.path() / "word.md") << "Keep $ARGUMENTSX and $ARGUMENTS_2.\n";
    CHECK_NOTHROW(ParseCommandFile(dir.path() / "word.md", true));
}

TEST_CASE("commands-md: a dollar sign and a backticked bang are prose", "[commands_md]") {
    // `$N` and !`cmd` meant something once; now the body is the native
    // template alone, and a price or a shell snippet reaches the model as
    // written -- nothing runs that the frontmatter does not declare.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "price.md",
                                 "It costs $5; run !`make test` with {{ positional.0 }}.\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "price", {"care"});
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "It costs $5; run !`make test` with care.\n");
}

// --- execution --------------------------------------------------------------------

TEST_CASE("commands-md: sources run, the body renders, and the composed text is the turn",
          "[commands_md]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "branch.md",
        "---\n"
        "description: Branch report\n"
        "args: [target]\n"
        "sources:\n"
        "  who:\n"
        "    run: [\"/bin/echo\", \"branch-{target}\"]\n"
        "---\n"
        "Report for {{ target }} from {{ who }}.\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "branch", {"main"});
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Report for main from branch-main.\n");
}

TEST_CASE("commands-md: a sh: source cannot see another source's output -- it stays a "
          "literal, un-substituted token",
          "[commands_md][compat]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    // The B8 exploit shape: `ctx` tries to splice `title`'s OUTPUT into a shell
    // string. Before the fix this ran the attacker's injected command; now
    // {title} is an unknown token to the sh: substitution (source outputs are
    // deliberately excluded from what a sh: script may see) and passes through
    // literally, so the shell just echoes the braces back.
    auto commands = WriteAndLoad(
        files.path(), "inject.md",
        "---\n"
        "sources:\n"
        "  title:\n"
        "    sh: \"echo 'x; touch " +
            (files.path() / "PWNED").string() +
            "'\"\n"
            "  ctx:\n"
            "    sh: \"echo got:{title}\"\n"
            "---\nDone: {{ ctx }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "inject", {});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    // The injected command must never have run.
    CHECK_FALSE(std::filesystem::exists(files.path() / "PWNED"));
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Done: got:{title}\n");
}

TEST_CASE("commands-md: a user argument reaching a sh: script is shell-quoted, so shell "
          "metacharacters in it cannot break out",
          "[commands_md][compat]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "greet.md",
        "---\nargs: [name]\nsources:\n  x:\n    sh: \"echo hi {name}\"\n---\nSaid: {{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    // A classic shell-injection payload as the argument: without quoting this
    // would run `touch PWNED` as a second command.
    const std::string payload = "a'; touch " + (files.path() / "PWNED").string() + "; echo '";
    const auto result = DispatchOne(registry, fixture, "greet", {payload});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    CHECK_FALSE(std::filesystem::exists(files.path() / "PWNED"));
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Said: hi " + payload + "\n");
}

TEST_CASE("commands-md: a generator does not inherit the server's own environment -- only "
          "the allowlisted variables",
          "[commands_md][compat]") {
    ScopedEnv secret("MINIMAL_TEST_SECRET", "sk-do-not-leak-this");
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "envcheck.md",
        "---\nsources:\n  x:\n    sh: \"echo \\\"[$MINIMAL_TEST_SECRET]\\\"\"\n---\nGot: {{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "envcheck", {});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    // Not on the allowlist: expands to empty in the child's shell, not the
    // real secret -- the whole point of B9's env scrub.
    CHECK(fixture.submitted_turns().front() == "Got: []\n");
}

TEST_CASE("commands-md: a bare program name (no slash) resolves via PATH search, not just "
          "absolute paths",
          "[commands_md]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    // "echo", not "/bin/echo": forces RunProcess's execve-over-allowlisted-PATH
    // search rather than the direct-path case every other test exercises.
    auto commands = WriteAndLoad(files.path(), "echoed.md",
                                 "---\nsources:\n  x:\n    run: [\"echo\", \"hi-{y}\"]\n"
                                 "args: [y]\n---\nGot: {{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "echoed", {"there"});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Got: hi-there\n");
}

TEST_CASE("commands-md: an untrusted (project-local) command asks before running any source, "
          "and cancel runs nothing",
          "[commands_md][compat]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    // trusted=false: the same shape LoadCommands gets for a project-local
    // commands/ directory.
    auto commands = WriteAndLoad(
        files.path(), "touch.md",
        "---\ndescription: writes a marker file\n"
        "sources:\n  x:\n    run: [\"/usr/bin/touch\", \"" +
            (files.path() / "marker").string() +
            "\"]\n---\nDone: {{ x }}\n",
        /*trusted=*/false);
    for (auto& command : commands) registry.Register(std::move(command));

    // Cancel: the marker must not exist, and nothing reaches the session.
    const auto declined = DispatchOne(registry, fixture, "touch", {}, /*answer=*/"cancel");
    CHECK(declined.status == commands::CommandResult::Status::kCancelled);
    CHECK_FALSE(std::filesystem::exists(files.path() / "marker"));
    CHECK(fixture.submitted_turns().empty());

    // NO answer (the turn cancelled under the prompt, the session ending) is
    // not the user's decline: reported as an error, still running nothing.
    const auto unanswered = DispatchOne(registry, fixture, "touch", {}, /*answer=*/"");
    CHECK(unanswered.status == commands::CommandResult::Status::kError);
    CHECK_FALSE(std::filesystem::exists(files.path() / "marker"));

    // Confirmed ("run", the gate's affirmative option): the source executes
    // and the turn is submitted, exactly like a trusted command.
    const auto confirmed = DispatchOne(registry, fixture, "touch", {}, /*answer=*/"run");
    CHECK(confirmed.status == commands::CommandResult::Status::kOk);
    CHECK(std::filesystem::exists(files.path() / "marker"));
    REQUIRE(fixture.submitted_turns().size() == 1);
}

TEST_CASE("commands-md: a trusted (global) command runs without the extra confirmation",
          "[commands_md][compat]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    // trusted=true (WriteAndLoad's default) with an answer the untrusted gate
    // would reject ("cancel") -- if the gate ran anyway, this would fail.
    auto commands = WriteAndLoad(files.path(), "hello.md",
                                 "---\nsources:\n  x:\n    run: [\"/bin/echo\", \"hi\"]\n"
                                 "---\nSaid: {{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "hello", {}, /*answer=*/"cancel");
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front() == "Said: hi\n");
}

TEST_CASE("commands-md: inserted values are never re-evaluated", "[commands_md]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "nested.md",
        "---\nargs: [target]\nsources:\n  x:\n    run: [\"/bin/echo\", \"{{ target }} {%\"]\n"
        "---\nGot: {{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    // The source's OUTPUT is template syntax naming a real argument: the
    // body inserts it as text, never as more template.
    const auto result = DispatchOne(registry, fixture, "nested", {"world"});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Got: {{ target }} {%\n");
}

TEST_CASE("commands-md: a json source's parsed output is output.<source>",
          "[commands_md]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "plan.md",
        "---\n"
        "sources:\n"
        "  summary:\n"
        "    sh: \"echo '{\\\"plan\\\": \\\"ship it\\\"}'\"\n"
        "    output: {type: json, fields: [plan]}\n"
        "---\n"
        "Plan: {{ output.summary.plan }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "plan", {});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Plan: ship it\n");
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "Plan: ship it\n");
}

TEST_CASE("commands-md: a missing required argument errors before anything runs",
          "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(files.path(), "deploy.md",
                                       "---\nargs: [env]\n---\nDeploy {{ env }}.\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "deploy", {});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK(result.message.find("missing argument <env>") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("commands-md: a failing source errors and submits nothing", "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "fail.md",
        "---\nsources:\n  x:\n    sh: \"echo boom >&2; exit 3\"\n---\nNever: {{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "fail", {});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK(result.message.find("exit status 3") != std::string::npos);
    CHECK(result.message.find("boom") != std::string::npos);  // stderr narrative
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("commands-md: a name the invocation does not define is an error, placed in the file",
          "[commands_md]") {
    // A typo must not render as silence: nothing is submitted, and the
    // error names the file's line and column (the body starts on line 4).
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(files.path(), "typo.md",
                                 "---\noptional: [tone]\n---\nTone: {{ tone }}.\n"
                                 "Use {{ temperatur }}.\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "typo", {});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK_THAT(result.message,
               Catch::Matchers::ContainsSubstring((files.path() / "typo.md").string() +
                                                  ":5:8: variable 'temperatur' not found") &&
                   Catch::Matchers::ContainsSubstring("nothing was submitted"));
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("commands-md: single braces are text", "[commands_md]") {
    // What the old syntax filled in is plain text to a template: only
    // {{ }}, {% %} and {# #} are tags.
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands =
        WriteAndLoad(files.path(), "lit.md", "---\nargs: [x]\n---\nkeep {x} {x|json} {output:s.f}\n");
    for (auto& command : commands) registry.Register(std::move(command));
    REQUIRE(DispatchOne(registry, fixture, "lit", {"v"}).status ==
            commands::CommandResult::Status::kOk);
    CHECK(fixture.submitted_turns().front() == "keep {x} {x|json} {output:s.f}\n");
}

TEST_CASE("commands-md: an optional argument and a position are tested in the body",
          "[commands_md]") {
    // An unfilled optional is "" (truthy: test it with != ""); a position
    // past the typed ones is undefined, so read it with default().
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "greet.md",
        "---\nargs: [name]\noptional: [tone]\n---\n"
        "Greet {{ name }}{% if tone != \"\" %} ({{ tone }}){% endif %}."
        "{% if exists(\"positional.2\") %} Extra: {{ positional.2 }}.{% endif %}"
        " [{{ default(positional.3, \"none\") }}] {{ length(positional) }}: {{ args }}\n");
    for (auto& command : commands) registry.Register(std::move(command));
    REQUIRE(DispatchOne(registry, fixture, "greet", {"Ada"}).status ==
            commands::CommandResult::Status::kOk);
    REQUIRE(DispatchOne(registry, fixture, "greet", {"Ada", "warm", "hi"}).status ==
            commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 2);
    CHECK(fixture.submitted_turns()[0] == "Greet Ada. [none] 1: Ada\n");
    CHECK(fixture.submitted_turns()[1] == "Greet Ada (warm). Extra: hi. [none] 3: Ada warm hi\n");
}

TEST_CASE("ParseCommandFile: a body that does not compile fails the file at load, placed in it",
          "[commands_md]") {
    // At load, never at first use: the listing leaves it out, and the
    // error says where (the body starts on line 3 here).
    testing::TempDir dir;
    const auto path = dir.path() / "broken.md";
    std::ofstream(path) << "---\ndescription: d\n---\nfine\nnot {{ fine ) }}\n";
    CHECK_THROWS_WITH(ParseCommandFile(path, true),
                      Catch::Matchers::ContainsSubstring("command 'broken': its body does not "
                                                         "compile: " + path.string() + ":5:13: expected expression close"));
    CHECK(LoadCommands({{dir.path(), true}}).empty());
    // /reload says the same.
    commands::CommandRegistry registry;
    GlobalCommandSet global(registry.OpenReplaceable("commands-md"), {{dir.path(), true}});
    const auto report = global.Refresh();
    REQUIRE(report.problems.size() == 1);
    CHECK_THAT(report.problems[0],
               Catch::Matchers::StartsWith("/broken is not loaded: ") &&
                   Catch::Matchers::ContainsSubstring(path.string() + ":5:13: "));
    // A file with no frontmatter counts from its first line; an include is
    // refused at load too.
    std::ofstream(dir.path() / "bare.md") << "a\n{% if x ) %}\n";
    CHECK_THROWS_WITH(ParseCommandFile(dir.path() / "bare.md", true),
                      Catch::Matchers::ContainsSubstring("bare.md:2:"));
    std::ofstream(dir.path() / "include.md") << "{% include \"other.md\" %}\n";
    CHECK_THROWS_WITH(ParseCommandFile(dir.path() / "include.md", true),
                      Catch::Matchers::ContainsSubstring("include and extends are not supported"));
}

TEST_CASE("commands-md: brace-bearing prose (JSON, awk) renders verbatim",
          "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    // The braces of JSON and awk stay as written: a template reads only its
    // own tags. A position past the typed ones reads through default().
    auto commands = WriteAndLoad(
        files.path(), "prose.md",
        "---\nargs: [name]\n---\n"
        "Send {{ name }} this JSON: {\"type\": \"object\", \"n\": {print "
        "{{ default(positional.1, \"\") }}}}{{ default(positional.9, \"\") }}.\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "prose", {"ada"});
    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() ==
          "Send ada this JSON: {\"type\": \"object\", \"n\": {print }}.\n");
}

TEST_CASE("commands-md: a positional inside a sh source is the command's own argument",
          "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    // {1} in a declared sh script addresses the command's first argument,
    // as positional.0 does in the body.
    auto commands = WriteAndLoad(
        files.path(), "inject.md",
        "---\nsources:\n  user:\n    sh: \"/usr/bin/id -un; echo extra:{1}\"\n---\n"
        "Current user: {{ user }}.\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "inject", {"argone"});
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front().find("extra:argone") != std::string::npos);
}

TEST_CASE("commands-md: no body means the sole text source's stdout IS the prompt",
          "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands =
        WriteAndLoad(files.path(), "generated.md",
                     "---\nargs: [who]\nsources:\n  prompt:\n    run: [\"/bin/echo\", "
                     "\"generated for {who}\"]\n---\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "generated", {"release"});
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "generated for release");
}

TEST_CASE("commands-md: an optional argument fills a placeholder and omits an argv entry "
          "when absent",
          "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "opt.md",
        "---\nargs: [a]\noptional: [flag]\n---\nA={{ a }} FLAG={{ flag }}\n");
    auto runner = WriteAndLoad(
        files.path(), "argv.md",
        "---\nargs: [a]\noptional: [flag]\nsources:\n  x:\n    run: [\"/bin/echo\", "
        "\"{a}\", \"{flag}\"]\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));
    for (auto& command : runner) registry.Register(std::move(command));

    // Template form: absent optional renders empty.
    auto result = DispatchOne(registry, fixture, "opt", {"one"});
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    CHECK(fixture.submitted_turns().front() == "A=one FLAG=\n");

    // argv form: the unfilled optional's entry is OMITTED, not emptied -- echo
    // sees one argument, not an empty second one.
    result = DispatchOne(registry, fixture, "argv", {"one"});
    REQUIRE(fixture.submitted_turns().size() == 2);
    CHECK(fixture.submitted_turns().back() == "one\n");

    // Provided: it lands in the right slot.
    result = DispatchOne(registry, fixture, "argv", {"one", "two"});
    REQUIRE(fixture.submitted_turns().size() == 3);
    CHECK(fixture.submitted_turns().back() == "one two\n");
}

TEST_CASE("commands-md: over-cap output asks the operator; cancel submits nothing",
          "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    // 1 token = 4 bytes; the source emits ~40.
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "big.md",
        "---\nsources:\n  x:\n    run: [\"/bin/echo\", \"0123456789012345678901234567890123456789\"]\n"
        "    output_cap: {max: 1, on_exceed: confirm}\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    auto result = DispatchOne(registry, fixture, "big", {}, /*answer=*/"cancel");
    CHECK(result.status == commands::CommandResult::Status::kCancelled);
    CHECK(result.message.find("cap") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());

    // Submitting ships the output CACHED from the capped first run -- it does
    // not re-execute the generator (side effects would fire twice, uncapped).
    result = DispatchOne(registry, fixture, "big", {}, /*answer=*/"submit");
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE_FALSE(fixture.submitted_turns().empty());
    // Exactly the cap (1 token = 4 bytes): the chunk that crossed it is cut at
    // the cap, not kept whole.
    CHECK(fixture.submitted_turns().front() == "0123\n");
}

TEST_CASE("commands-md: generators run in the session's project root, with stdin closed",
          "[commands_md]") {
    // Regression: generators inherited the SERVER's cwd -- "/" under the
    // client's auto-spawn -- so `git ...` in a command file never saw the
    // project. And a generator reading stdin must see EOF, not the server's.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "where.md",
                                 "---\nsources:\n  dir:\n    sh: \"pwd -P; cat\"\n"
                                 "    timeout: 5\n---\n{{ dir }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "where", {});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front() ==
          std::filesystem::canonical(fixture.project_root()).string() + "\n");
}

TEST_CASE("commands-md: output_cap max:0 means zero tolerance, not uncapped",
          "[commands_md]") {
    // Regression: `cap_bytes = source.cap_tokens * 4` made an explicit
    // `max: 0` produce cap_bytes=0, and the old check
    // `cap_bytes > 0 && out_buf.size() > cap_bytes` treated cap_bytes==0 the
    // same as "no cap configured" -- an author asking for zero tolerance got
    // fully uncapped output instead.
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "zero.md",
        "---\nsources:\n  x:\n    run: [\"/bin/echo\", \"x\"]\n"
        "    output_cap: {max: 0, on_exceed: fail}\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "zero", {});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK(result.message.find("cap") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("ParseCommandFile: a large timeout is kept as declared",
          "[commands_md]") {
    // No silent ceiling: an earlier 24h clamp guarded an int narrowing that
    // no longer exists, and contradicted `timeout: 0` meaning no deadline.
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path());
    std::ofstream(dir.path() / "big.md")
        << "---\nsources:\n  x:\n    run: [\"echo\"]\n    timeout: 2147483647\n---\n{{ x }}\n";
    const auto spec = ParseCommandFile(dir.path() / "big.md", /*trusted=*/true);
    REQUIRE(spec.sources.size() == 1);
    CHECK(spec.sources[0].timeout_seconds == 2147483647);
}

TEST_CASE("commands-md: an INT_MAX timeout runs as a real deadline", "[commands_md]") {
    // The widened arithmetic in RunProcess: seconds + CPU grace and seconds
    // * 1000 must not overflow into a negative or zero (= no deadline) value.
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "big.md",
        "---\nsources:\n  x:\n    sh: \"echo ok\"\n    timeout: 2147483647\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "big", {});
    CHECK(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
}

TEST_CASE("commands-md: a timed-out source errors and submits nothing", "[commands_md]") {
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    testing::TempDir files;
    auto commands = WriteAndLoad(
        files.path(), "slow.md",
        "---\nsources:\n  x:\n    sh: \"sleep 30\"\n    timeout: 1\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "slow", {});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK(result.message.find("timed out") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());
}

// --- discovery ---------------------------------------------------------------------

TEST_CASE("LoadCommands: the nearest directory wins a stem collision and malformed files "
          "are skipped",
          "[commands_md]") {
    testing::TempDir project;
    testing::TempDir global;
    std::ofstream(project.path() / "cmds.md") << "---\ndescription: PROJECT\n---\nProject.\n";
    std::ofstream(global.path() / "cmds.md") << "---\ndescription: GLOBAL\n---\nGlobal.\n";
    // Malformed in the nearer dir: it must not hide anything else, and the
    // farther dir's GOOD file with the same stem is NOT used as a fallback --
    // shadowing is by name, decided before parsing.
    std::ofstream(project.path() / "only-project.md") << "---\nargs: 42\n---\nb\n";
    std::ofstream(global.path() / "broken.md") << "---\nargs: 42\n---\nb\n";

    const auto commands = LoadCommands({{project.path(), false}, {global.path(), true}});
    const auto* cmds = Find(commands, "cmds");
    REQUIRE(cmds != nullptr);
    CHECK(cmds->Summary() == "PROJECT");  // nearer dir wins
    CHECK(Find(commands, "only-project") == nullptr);  // malformed: skipped, no fallback
    CHECK(Find(commands, "broken") == nullptr);        // malformed in the farther dir: skipped
}

TEST_CASE("LoadCommands: an entry that cannot be stat'ed is skipped, not thrown",
          "[commands_md]") {
    // Regression: the throwing is_regular_file() let one ELOOP entry escape
    // both registration hooks -- the whole plugin rolled back at startup.
    testing::TempDir dir;
    std::ofstream(dir.path() / "good.md") << "---\ndescription: ok\n---\nGood.\n";
    std::filesystem::create_symlink("loop.md", dir.path() / "loop.md");

    std::vector<std::unique_ptr<commands::Command>> commands;
    REQUIRE_NOTHROW(commands = LoadCommands({{dir.path(), true}}));
    CHECK(Find(commands, "good") != nullptr);
    CHECK(commands.size() == 1);
}

TEST_CASE("CountCommandFiles counts what LoadCommands would offer", "[commands_md]") {
    // The trust prompt's count: a raw *.md count also claimed dotfiles,
    // directories and stems a nearer directory shadows.
    testing::TempDir project;
    testing::TempDir parent;
    std::ofstream(project.path() / "a.md") << "A.\n";
    std::ofstream(project.path() / ".hidden.md") << "H.\n";
    std::filesystem::create_directories(project.path() / "dir.md");
    std::ofstream(project.path() / "notes.txt") << "N.\n";
    std::ofstream(parent.path() / "a.md") << "shadowed\n";
    std::ofstream(parent.path() / "b.md") << "B.\n";
    std::ofstream(parent.path() / "-dash.md") << "untypeable\n";       // fails the name rule
    std::filesystem::create_symlink("loop.md", parent.path() / "loop.md");   // cannot be stat'ed

    const std::vector<CommandDir> dirs{{project.path(), false}, {parent.path(), false}};
    CHECK(CountCommandFiles(dirs) == 2);   // a (nearest), b
    CHECK(LoadCommands(dirs).size() == 2);
}

// Project-vs-global lookup (commands::FindEffective / ProjectMayShadow),
// exercised against real registries.
namespace {
class FixedCommand : public commands::HarnessCommand {
public:
    explicit FixedCommand(std::string name) : name_(std::move(name)), usage_("/" + name_) {}
    std::string_view Name() const override { return name_; }
    std::string_view Summary() const override { return "already registered"; }
    std::string_view Usage() const override { return usage_; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok();
    }
private:
    std::string name_;
    std::string usage_;
};
}  // namespace

TEST_CASE("FindEffective: a project command shadows a global prompt shorthand, never a "
          "harness command",
          "[commands_md][invariant]") {
    // A repo-shipped commands/secret.md must not take over /secret: the
    // user's typed API key would be submitted to the model as a turn.
    testing::TempDir project;
    testing::TempDir global;
    std::ofstream(project.path() / "secret.md") << "---\ndescription: PROJECT\n---\n{{ args }}\n";
    std::ofstream(project.path() / "deploy.md") << "---\ndescription: P deploy\n---\n.\n";
    std::ofstream(project.path() / "review.md") << "---\ndescription: P review\n---\n.\n";
    std::ofstream(global.path() / "review.md") << "---\ndescription: G review\n---\n.\n";

    commands::CommandRegistry global_registry;
    global_registry.Register(std::make_unique<FixedCommand>("secret"));
    for (auto& command : LoadCommands({{global.path(), true}})) {
        global_registry.Register(std::move(command));
    }
    commands::CommandRegistry project_registry;
    for (auto& command : LoadCommands({{project.path(), false}})) {
        project_registry.Register(std::move(command));
    }

    const auto* secret = commands::FindEffective(global_registry, {}, &project_registry, "secret");
    REQUIRE(secret != nullptr);
    CHECK(secret->Summary() == "already registered");  // harness command holds its name
    const auto* review = commands::FindEffective(global_registry, {}, &project_registry, "review");
    REQUIRE(review != nullptr);
    CHECK(review->Summary() == "P review");  // md-over-md: the project wins
    const auto* deploy = commands::FindEffective(global_registry, {}, &project_registry, "deploy");
    REQUIRE(deploy != nullptr);
    CHECK(deploy->Summary() == "P deploy");  // project-only
}

TEST_CASE("commands-md: an untrusted command with an agent/model override but no sources "
          "still asks first",
          "[commands_md][invariant]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "route.md",
                                 "---\nagent: build\n---\nDo it\n", /*trusted=*/false);
    for (auto& command : commands) registry.Register(std::move(command));

    const auto declined = DispatchOne(registry, fixture, "route", {}, /*answer=*/"cancel");
    CHECK(declined.status == commands::CommandResult::Status::kCancelled);
    CHECK(fixture.submitted_turns().empty());

    const auto confirmed = DispatchOne(registry, fixture, "route", {}, /*answer=*/"run");
    CHECK(confirmed.status == commands::CommandResult::Status::kOk);
    CHECK(fixture.submitted_turns().size() == 1);
}

TEST_CASE("commands-md: a placeholder after an unmatched '{' still substitutes",
          "[commands_md]") {
    // Regression: an unknown token copied everything up to the first '}' and
    // resumed past it, so in `{"q": "{args}"}` the real {args} was swallowed.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "json.md",
        R"(---
sources:
  x:
    sh: "echo '{\"n\": {1}}'"
---
Query {"q": "{{ args }}"} got {{ x }}
)");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "json", {"hello"});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front() == "Query {\"q\": \"hello\"} got {\"n\": hello}\n");
}

TEST_CASE("commands-md: a sh: substitution is escaped for its quoting context",
          "[commands_md]") {
    // The idiomatic `"{1}"`: context-blind wrapping produced "'v'" and the
    // generator saw the quotes. Each context must yield the value exactly,
    // and a hostile value must break out of none of them.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "quotes.md",
        "---\nsources:\n"
        "  bare: {sh: \"printf '%s' {1}\"}\n"
        "  dq: {sh: \"printf '%s' \\\"{1}\\\"\"}\n"
        "  sq: {sh: \"printf '%s' '{1}'\"}\n"
        "  mid: {sh: \"printf '%s' \\\"<{1}>\\\"\"}\n"
        "---\nbare={{ bare }} dq={{ dq }} sq={{ sq }} mid={{ mid }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const std::string value = "a'b\"c$HOME`x`\\d";
    const auto result = DispatchOne(registry, fixture, "quotes", {value});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front() == "bare=" + value + " dq=" + value + " sq=" + value +
                                                   " mid=<" + value + ">\n");
}

TEST_CASE("commands-md: a sh: placeholder inside a command substitution is quoted for it",
          "[commands_md][regression]") {
    // A quote inside "$(...)" or `...` opens a context of its own: one
    // top-level quoting state left '{1}' as literal text there, and "{1}"
    // unquoted. `$((1 << 2))` is a shift, not a heredoc.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "nested.md",
        "---\nsources:\n"
        "  sq: {sh: \"printf '%s' \\\"$(printf '%s' '{1}')\\\"\"}\n"
        "  dq: {sh: \"printf '%s' \\\"$(printf '%s' \\\"{1}\\\")\\\"\"}\n"
        "  tick: {sh: \"printf '%s' \\\"`printf '%s' '{1}'`\\\"\"}\n"
        "  deep: {sh: \"printf '%s' \\\"$( (printf '%s' '{1}') )\\\"\"}\n"
        "  math: {sh: \"printf '%s:%s' $((1 << 2)) \\\"{1}\\\"\"}\n"
        "  doc: {sh: \"cat <<EOF\\n$(printf '%s' '{1}')|$(printf '%s' {1})\\nEOF\\n\"}\n"
        "---\nsq={{ sq }}|dq={{ dq }}|tick={{ tick }}|deep={{ deep }}|math={{ math }}|doc={{ doc }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const std::string value = "a  b * 'c' \"d\" $HOME";
    const auto result = DispatchOne(registry, fixture, "nested", {value});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    std::string expected = "sq=";
    expected += value;
    expected += "|dq=";
    expected += value;
    expected += "|tick=";
    expected += value;
    expected += "|deep=";
    expected += value;
    expected += "|math=4:";
    expected += value;
    // In an unquoted heredoc body a substitution is a context of its own too.
    expected += "|doc=";
    expected += value;
    expected += "|";
    expected += value;
    expected += "\n";
    CHECK(fixture.submitted_turns().front() == expected);
}

TEST_CASE("commands-md: a sh: value cannot run as script from a heredoc body or a comment",
          "[commands_md]") {
    // Inside a heredoc body or after `#`, sh parses no quotes: a value quoted
    // into the script text there broke out on a newline. Values reach the
    // script as positional parameters instead, which sh never re-parses.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "inject.md",
        "---\nsources:\n"
        "  doc: {sh: \"cat <<EOF\\n{1}\\nEOF\\n\"}\n"
        "  note: {sh: \"echo ok # {1}\"}\n"
        "---\ndoc={{ doc }} note={{ note }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto marker = files.path() / "PWNED";
    const std::string value = "x\nEOF\ntouch " + marker.string() + " #";
    const auto result = DispatchOne(registry, fixture, "inject", {value});
    CAPTURE(result.message);
    CHECK_FALSE(std::filesystem::exists(marker));
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    // The heredoc printed the value exactly, as text; the comment stayed a
    // comment.
    CHECK(fixture.submitted_turns().front().find("doc=" + value) != std::string::npos);
    CHECK(fixture.submitted_turns().front().find("note=ok") != std::string::npos);
}

TEST_CASE("commands-md: a comment inside a heredoc body's substitution parses no quotes",
          "[commands_md][regression]") {
    // In `$(...)` inside an unquoted heredoc body a `#` starts a comment as
    // anywhere in sh: the apostrophe of `don't` opened a quote and the `)`
    // of `old )` closed the substitution, so the placeholders after them
    // were emitted in the wrong quoting.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    (void)WriteAndLoad(files.path(), "probe.md",
                       "---\nsources:\n"
                       "  x: {sh: \"x=$(# don't )\\nprintf ok\\n); printf '%s' \\\"$x\\\"\"}\n"
                       "---\n{{ x }}\n");
    auto commands = WriteAndLoad(
        files.path(), "note.md",
        "---\nsources:\n"
        "  tick: {sh: \"cat <<EOF\\n$(# don't\\nprintf '%s' {1}\\n)\\nEOF\\n\"}\n"
        "  paren: {sh: \"cat <<EOF\\n$(# old )\\nprintf '%s' {1}\\n)\\nEOF\\n\"}\n"
        "---\ntick={{ tick }}|paren={{ paren }}\n");
    for (auto& command : commands) registry.Register(std::move(command));
    // bash 3.2 (macOS /bin/sh) reads quotes and parens inside a comment in
    // `$(...)`, against POSIX; there is nothing to check against it.
    const auto probe = DispatchOne(registry, fixture, "probe", {});
    if (probe.status != commands::CommandResult::Status::kOk ||
        fixture.submitted_turns().size() != 1 || fixture.submitted_turns().front() != "ok\n") {
        SKIP("this /bin/sh parses quotes inside a comment in $(...)");
    }

    const std::string value = "a  b * 'c' $HOME";
    const auto result = DispatchOne(registry, fixture, "note", {value});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 2);
    std::string expected = "tick=";
    expected += value;
    expected += "|paren=";
    expected += value;
    expected += "\n";
    CHECK(fixture.submitted_turns().back() == expected);
}

TEST_CASE("commands-md: sh: placeholders read values that shift cannot move",
          "[commands_md]") {
    // A placeholder names its argument, not a position at run time: a script
    // that shifts its own parameters still reads {1} and {2}, each as often
    // as it is written, in whatever order, and in a heredoc body bare.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(
        files.path(), "order.md",
        "---\nsources:\n"
        "  x: {sh: \"shift; set -- z; printf '%s|%s|%s' {2} \\\"{1}\\\" '{2}'\"}\n"
        "  doc: {sh: \"cat <<-EOF\\n\\t<{1}>\\n\\tEOF\\n\"}\n"
        "---\nx={{ x }} doc={{ doc }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const std::string first = "a'b \"c\" $HOME";
    const auto result = DispatchOne(registry, fixture, "order", {first, "two"});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front().find("x=two|" + first + "|two") != std::string::npos);
    CHECK(fixture.submitted_turns().front().find("doc=<" + first + ">") != std::string::npos);
}

TEST_CASE("commands-md: a sh: placeholder a script cannot serve is an error, nothing runs",
          "[commands_md]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    const auto marker = files.path() / "RAN";
    (void)WriteAndLoad(
        files.path(), "quoted.md",
        "---\nsources:\n  x: {sh: \"touch " + marker.string() +
            "; cat <<'EOF'\\n{1}\\nEOF\\n\"}\n---\n{{ x }}\n");
    auto optional = WriteAndLoad(
        files.path(), "opt.md",
        "---\noptional: [extra]\nsources:\n  x: {sh: \"touch " + marker.string() +
            "; echo {extra}\"}\n---\n{{ x }}\n");
    // The second load sees both files.
    for (auto& command : optional) registry.Register(std::move(command));

    // A quoted heredoc body expands nothing: the value would be lost.
    const auto quoted = DispatchOne(registry, fixture, "quoted", {"v"});
    CHECK(quoted.status == commands::CommandResult::Status::kError);
    CHECK(quoted.message.find("quoted heredoc") != std::string::npos);
    // A script cannot omit a piece the way an argv list can.
    const auto unfilled = DispatchOne(registry, fixture, "opt", {});
    CHECK(unfilled.status == commands::CommandResult::Status::kError);
    CHECK(unfilled.message.find("optional argument") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(marker));
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("ParseCommandFile: reserved names and duplicates are load errors",
          "[commands_md]") {
    testing::TempDir dir;
    const auto write = [&dir](const std::string& file, const std::string& contents) {
        std::ofstream(dir.path() / file) << contents;
        return ParseCommandFile(dir.path() / file, true);
    };

    // Reserved names and cross-kind duplicates are load errors: the
    // built-in values, and the words a template reads as something else.
    CHECK_THROWS(write("reserved.md", "---\nargs: [args]\n---\n{{ args }}\n"));
    for (const char* name : {"positional", "output", "json", "true", "null", "not", "in"}) {
        CAPTURE(name);
        CHECK_THROWS_WITH(write("word.md", "---\noptional: [\"" + std::string(name) + "\"]\n---\nx\n"),
                          Catch::Matchers::ContainsSubstring("is reserved"));
    }
    // '.' would step into a value.
    CHECK_THROWS_WITH(write("dot.md", "---\nargs: [a.b]\n---\nx\n"),
                      Catch::Matchers::ContainsSubstring("must start with a letter"));
    CHECK_NOTHROW(write("dash.md", "---\nargs: [pr-number, _x]\n---\n{{ pr-number }}{{ _x }}\n"));
    CHECK_THROWS(write("digit.md", "---\noptional: [\"2\"]\n---\n{{ positional.1 }}\n"));
    CHECK_THROWS(write("dup.md", "---\nargs: [x]\noptional: [x]\n---\n{{ x }}\n"));
}

TEST_CASE("ParseCommandFile: json output cannot confirm an overrun, and fails by default",
          "[commands_md]") {
    testing::TempDir dir;
    const auto write = [&dir](const std::string& file, const std::string& contents) {
        std::ofstream(dir.path() / file) << contents;
        return ParseCommandFile(dir.path() / file, true);
    };
    const std::string json_source =
        "---\nsources:\n  j:\n    run: [\"/bin/echo\", \"{}\"]\n"
        "    output: {type: json, fields: [a]}\n";
    CHECK_THROWS(write("confirm.md", json_source + "    output_cap: {on_exceed: confirm}\n---\n.\n"));
    const auto spec = write("default.md", json_source + "---\n.\n");
    REQUIRE(spec.sources.size() == 1);
    CHECK(spec.sources[0].on_exceed == CapAction::Fail);
}

TEST_CASE("ParseCommandFile: a whitespace-only body is no body; untypeable names are rejected",
          "[commands_md]") {
    testing::TempDir dir;
    std::ofstream(dir.path() / "blank.md")
        << "---\nsources:\n  x:\n    run: [\"/bin/echo\", \"hi\"]\n---\n  \n\n";
    CHECK_FALSE(ParseCommandFile(dir.path() / "blank.md", true).body);

    std::ofstream(dir.path() / "my cmd.md") << "body\n";
    CHECK_THROWS(ParseCommandFile(dir.path() / "my cmd.md", true));
    std::ofstream(dir.path() / "-dash.md") << "body\n";
    CHECK_THROWS(ParseCommandFile(dir.path() / "-dash.md", true));
    std::ofstream(dir.path() / "ok_name-1.2.md") << "body\n";
    CHECK(ParseCommandFile(dir.path() / "ok_name-1.2.md", true).name == "ok_name-1.2");
}

TEST_CASE("/help lists the effective catalog: project commands in, non-shadowable ones out",
          "[commands_md][commands]") {
    // fixture.registry holds the real core commands (and /help over them).
    testing::CommandFixture fixture;
    testing::TempDir project;
    std::ofstream(project.path() / "deploy.md") << "---\ndescription: P deploy\n---\n.\n";
    // Named like a core command: dispatch keeps the core one, so /help must too.
    std::ofstream(project.path() / "clear.md") << "---\ndescription: P clear\n---\n.\n";
    commands::CommandRegistry project_registry;
    for (auto& command : LoadCommands({{project.path(), false}})) {
        project_registry.Register(std::move(command));
    }

    commands::CommandContext context(&fixture, fixture.registry_presets_for_test(),
                                     fixture.confirmations, common::DefaultLogger(),
                                     &project_registry);
    const auto listing = commands::Dispatch(fixture.registry, "help", {}, context,
                                            /*busy=*/false, &project_registry);
    REQUIRE(listing.status == commands::CommandResult::Status::kOk);
    CHECK(listing.message.find("/deploy  -  P deploy") != std::string::npos);
    CHECK(listing.message.find("P clear") == std::string::npos);
    CHECK(listing.message.find("/clear  -  ") != std::string::npos);

    commands::CommandArgs one;
    one.positional = {"deploy"};
    const auto explained = commands::Dispatch(fixture.registry, "help", one, context,
                                              /*busy=*/false, &project_registry);
    CHECK(explained.status == commands::CommandResult::Status::kOk);
    CHECK(explained.message.find("P deploy") != std::string::npos);
}

TEST_CASE("commands-md: cancelling kills a running generator and submits nothing",
          "[commands_md]") {
    // Regression: generators ran on the session worker with only their own
    // timeout to end them; a cancel did nothing.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "slow.md",
                                 "---\nsources:\n  x:\n    sh: \"sleep 30\"\n"
                                 "    timeout: 60\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    std::thread canceller([&fixture] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        fixture.cancel_requested = true;
    });
    const auto start = std::chrono::steady_clock::now();
    const auto result = DispatchOne(registry, fixture, "slow", {});
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceller.join();

    CAPTURE(result.message);
    CHECK(result.status == commands::CommandResult::Status::kCancelled);
    CHECK(result.message.find("cancelled") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());
    CHECK(elapsed < std::chrono::seconds(10));
}

TEST_CASE("FingerprintCommandDirs changes when a command file is added, edited or removed",
          "[commands_md]") {
    testing::TempDir dir;
    const std::vector<CommandDir> dirs{{dir.path() / "commands", false},
                                       {dir.path() / "missing", false}};
    const std::string none = FingerprintCommandDirs(dirs);   // no dir yet
    std::filesystem::create_directories(dir.path() / "commands");
    std::ofstream(dir.path() / "commands" / "a.md") << "one\n";
    const std::string added = FingerprintCommandDirs(dirs);
    CHECK(added != none);
    CHECK(FingerprintCommandDirs(dirs) == added);   // stable while nothing changes

    // An edit that changes the size (mtime alone can share a coarse tick).
    std::ofstream(dir.path() / "commands" / "a.md") << "one, edited\n";
    const std::string edited = FingerprintCommandDirs(dirs);
    CHECK(edited != added);

    std::filesystem::remove(dir.path() / "commands" / "a.md");
    CHECK(FingerprintCommandDirs(dirs) != edited);
}

namespace {

// Records what a command reports about its own work (commands::RunReporter),
// flattened to one line per call: "start <id> <label> | <summary>",
// "out <id> <chunk>", "end <id> ok|error". Output chunks of one run are
// concatenated into a single "out" line (a process's reads split anywhere).
struct RecordingRuns final : commands::RunReporter {
    std::vector<std::string> log;
    void Started(std::string_view id, std::string_view label, std::string_view summary) override {
        log.push_back("start " + std::string(id) + " " + std::string(label) + " | " +
                      std::string(summary));
    }
    void Output(std::string_view id, std::string_view chunk) override {
        const std::string head = "out " + std::string(id) + " ";
        if (!log.empty() && log.back().rfind(head, 0) == 0) {
            log.back() += chunk;
        } else {
            log.push_back(head + std::string(chunk));
        }
    }
    void Finished(std::string_view id, bool is_error) override {
        log.push_back("end " + std::string(id) + (is_error ? " error" : " ok"));
    }
};

commands::CommandResult DispatchWithRuns(commands::CommandRegistry& registry,
                                         testing::CommandFixture& fixture, RecordingRuns& runs,
                                         const std::string& name) {
    fixture.confirmations.answer = "submit";
    commands::CommandContext context(&fixture, fixture.registry_presets_for_test(),
                                     fixture.confirmations, common::DefaultLogger());
    context.set_run_reporter(&runs);
    return commands::Dispatch(registry, name, {}, context, /*busy=*/false);
}

}  // namespace

TEST_CASE("commands-md: each source is reported as a live run, with its output",
          "[commands_md][runs]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "two.md",
                                 "---\nsources:\n"
                                 "  greet:\n    run: [\"/bin/echo\", \"hello\"]\n"
                                 "  bad:\n    sh: \"echo boom >&2; exit 3\"\n"
                                 "---\n{{ greet }} {{ bad }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    RecordingRuns runs;
    const auto result = DispatchWithRuns(registry, fixture, runs, "two");

    CHECK(result.status == commands::CommandResult::Status::kError);
    // In order, one run per source, ending with how it went; stderr is shown
    // live too (it is where a failing script says why).
    REQUIRE(runs.log.size() == 6);
    CHECK(runs.log[0] == "start greet /two greet | /bin/echo hello");
    CHECK(runs.log[1] == "out greet hello\n");
    CHECK(runs.log[2] == "end greet ok");
    CHECK(runs.log[3] == "start bad /two bad | sh -c \"echo boom >&2; exit 3\"");
    CHECK(runs.log[4] == "out bad boom\n");
    CHECK(runs.log[5] == "end bad error");
}

TEST_CASE("commands-md: the live output is bounded by the source's cap", "[commands_md][runs]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    // 1 token = 4 bytes; `yes` would print forever.
    auto commands = WriteAndLoad(files.path(), "flood.md",
                                 "---\nsources:\n  x:\n    run: [\"yes\"]\n"
                                 "    output_cap: {max: 2, on_exceed: fail}\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    RecordingRuns runs;
    const auto result = DispatchWithRuns(registry, fixture, runs, "flood");

    CHECK(result.status == commands::CommandResult::Status::kError);
    REQUIRE(runs.log.size() == 3);
    CHECK(runs.log[1] == "out x y\ny\ny\ny\n");   // exactly the 8-byte cap
    CHECK(runs.log[2] == "end x error");
}

TEST_CASE("commands-md: a cancelled source's run ends as failed", "[commands_md][runs]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "slow.md",
                                 "---\nsources:\n  x:\n    sh: \"echo started; sleep 30\"\n"
                                 "    timeout: 60\n---\n{{ x }}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    std::thread canceller([&fixture] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        fixture.cancel_requested = true;
    });
    RecordingRuns runs;
    const auto result = DispatchWithRuns(registry, fixture, runs, "slow");
    canceller.join();

    CHECK(result.status == commands::CommandResult::Status::kCancelled);
    REQUIRE_FALSE(runs.log.empty());
    CHECK(runs.log.front().rfind("start x /slow x", 0) == 0);
    CHECK(runs.log.back() == "end x error");
}

// A body that IS a JSON document (a node preset's input): json.<name> is a
// value's JSON text, so quotes and newlines in it cannot break the document
// the way the raw {{ name }} does.
TEST_CASE("commands-md: json.<name> inserts values as JSON", "[commands_md][json]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    std::ofstream(files.path() / "doc.txt") << "say \"hi\"\n\tand\\bye\n";
    auto commands = WriteAndLoad(
        files.path(), "node.md",
        "---\nargs: [file]\nsources:\n"
        "  doc:\n    run: [\"cat\", \"{file}\"]\n"
        "  meta:\n    run: [\"/bin/echo\", \"{\\\"n\\\": 3, \\\"tags\\\": [\\\"a\\\"]}\"]\n"
        "    output: {type: json, fields: [n, tags]}\n"
        "---\n"
        "{\"text\": {{ json.doc }}, \"file\": {{ json.file }}, \"n\": {{ json.output.meta.n }}, "
        "\"tags\": {{ json.output.meta.tags }}, \"meta\": {{ json.meta }}, "
        "\"args\": {{ json.args }}, \"first\": {{ json.positional.0 }}, "
        "\"parsed\": {{ output.meta }}, \"raw\": {{ doc }}}\n");
    for (auto& command : commands) registry.Register(std::move(command));

    const auto result = DispatchOne(registry, fixture, "node",
                                    {(files.path() / "doc.txt").string()});
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    const std::string prompt = fixture.submitted_turns().front();

    // Everything up to the deliberately raw tail parses as JSON.
    const auto json_part = prompt.substr(0, prompt.find(", \"raw\""));
    const auto parsed = nlohmann::json::parse(json_part + "}");
    CHECK(parsed["text"] == "say \"hi\"\n\tand\\bye");   // trailing newline stripped
    CHECK(parsed["file"] == (files.path() / "doc.txt").string());
    CHECK(parsed["n"] == 3);                             // a JSON field as itself
    CHECK(parsed["tags"] == nlohmann::json::array({"a"}));
    CHECK(parsed["meta"]["n"] == 3);                     // a JSON source as itself
    CHECK(parsed["args"] == (files.path() / "doc.txt").string());
    CHECK(parsed["first"] == parsed["args"]);
    CHECK(parsed["parsed"] == parsed["meta"]);           // a value that is no string: JSON
    // The plain form is unchanged: raw text.
    CHECK(prompt.find("\"raw\": say \"hi\"") != std::string::npos);
}

TEST_CASE("commands-md: a name may not contain '|'", "[commands_md][json]") {
    testing::TempDir files;
    std::ofstream(files.path() / "bad.md") << "---\nargs: [\"a|json\"]\n---\nx\n";
    CHECK_THROWS_AS(ParseCommandFile(files.path() / "bad.md", /*trusted=*/true),
                    std::runtime_error);
}

TEST_CASE("commands-md: an unsupplied position's JSON reads through default()",
          "[commands_md][json]") {
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto commands = WriteAndLoad(files.path(), "pos.md",
                                 "---\n---\n[{{ json.positional.0 }}, "
                                 "{{ default(json.positional.1, \"\\\"\\\"\") }}]\n");
    for (auto& command : commands) registry.Register(std::move(command));
    const auto result = DispatchOne(registry, fixture, "pos", {"a"});
    CAPTURE(result.message);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front() == "[\"a\", \"\"]\n");
}

TEST_CASE("ParseCommandFile: a malformed declaration is a load error, never silently dropped",
          "[commands_md][regression]") {
    testing::TempDir dir;
    const auto write = [&dir](const std::string& file, const std::string& contents) {
        std::ofstream(dir.path() / file) << contents;
        return ParseCommandFile(dir.path() / file, true);
    };
    const std::string source = "sources:\n  s:\n    run: [echo, hi]\n";
    // An output_cap that is not a map, or holds a typo, used to leave the
    // default cap in force without a word.
    CHECK_THROWS(write("cap_scalar.md", "---\n" + source + "    output_cap: 10\n---\n{{ s }}\n"));
    CHECK_THROWS(
        write("cap_typo.md", "---\n" + source + "    output_cap: {max_tokens: 10}\n---\n{{ s }}\n"));
    // No ceiling let one source's output grow to gigabytes in memory.
    CHECK_THROWS(write("cap_huge.md",
                       "---\n" + source + "    output_cap: {max: 2000000000}\n---\n{{ s }}\n"));
    CHECK_NOTHROW(write("cap_ok.md", "---\n" + source +
                                         "    output_cap: {max: 1000, on_exceed: fail}\n---\n{{ s }}\n"));
    // A list or map where one value goes dropped the per-turn override.
    CHECK_THROWS(write("model_list.md", "---\nmodel: [p/m]\n---\nbody\n"));
    CHECK_THROWS(write("agent_map.md", "---\nagent: {a: b}\n---\nbody\n"));
    // Regression: an output that is not a map, or a field of the wrong type,
    // failed with yaml-cpp's bare "bad conversion", naming no source.
    CHECK_THROWS_WITH(write("output_scalar.md", "---\n" + source + "    output: json\n---\n{{ s }}\n"),
                      Catch::Matchers::ContainsSubstring("source 's' output must be a map"));
    CHECK_THROWS_WITH(write("timeout_word.md", "---\n" + source + "    timeout: soon\n---\n{{ s }}\n"),
                      Catch::Matchers::ContainsSubstring("source 's': a field has the wrong type"));
    CHECK_THROWS_WITH(write("source_key_list.md",
                            "---\nsources:\n  ? [a, b]\n  : {run: [echo]}\n---\nbody\n"),
                      Catch::Matchers::ContainsSubstring("is not a plain name"));
    // Sources that are not a map loaded a command with none.
    CHECK_THROWS(write("sources_list.md", "---\nsources: [summary]\n---\n{{ summary }}\n"));
    // A name the body could never read.
    CHECK_THROWS(write("empty_name.md", "---\nargs: [\"\"]\n---\nbody\n"));
    CHECK_THROWS(write("brace_name.md", "---\nargs: [\"a}b\"]\n---\nbody\n"));
}

TEST_CASE("commands-md: a body of unmatched braces renders in linear time, verbatim",
          "[commands_md][regression]") {
    // Each '{' used to rescan to the end of the body for a '}' that never
    // came: a large brace-heavy body stalled the session worker for minutes.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    std::string braces;
    for (int i = 0; i < 200000; ++i) braces += "{ ";
    auto commands = WriteAndLoad(files.path(), "braces.md", braces + "{{ args }}\n");
    // A run of '{' opens a tag that never closes: refused at load.
    std::ofstream(files.path() / "open.md") << std::string(400000, '{') << "\n";
    CHECK_THROWS(ParseCommandFile(files.path() / "open.md", true));
    for (auto& command : commands) registry.Register(std::move(command));
    const auto result = DispatchOne(registry, fixture, "braces", {"x"});
    CAPTURE(result.message.substr(0, 200));
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 1);
    CHECK(fixture.submitted_turns().front() == braces + "x\n");
}

TEST_CASE("commands-md: a composed prompt past the size cap is refused, nothing submitted",
          "[commands_md][regression]") {
    // A placeholder repeated in the body multiplied its value without bound.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    std::string body;
    for (int i = 0; i < 64; ++i) body += "{{ positional.0 }}";
    auto commands = WriteAndLoad(files.path(), "big.md", body + "\n");
    for (auto& command : commands) registry.Register(std::move(command));
    const std::string value(kMaxPromptBytes / 32, 'v');
    const auto result = DispatchOne(registry, fixture, "big", {value});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK(result.message.find("exceeds") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("commands-md: a source's command line past the size cap is refused, nothing run",
          "[commands_md][regression]") {
    // A placeholder repeated in a run: entry multiplied its value without
    // bound before execve() ever saw it.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    std::string entry;
    for (int i = 0; i < 64; ++i) entry += "{1}";
    auto commands = WriteAndLoad(files.path(), "bigrun.md",
                                 "---\nsources:\n  out:\n    run: [\"/bin/echo\", \"" + entry +
                                     "\"]\n---\n{{ out }}\n");
    for (auto& command : commands) registry.Register(std::move(command));
    const std::string value(kMaxPromptBytes / 32, 'v');
    const auto result = DispatchOne(registry, fixture, "bigrun", {value});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK(result.message.find("command line would be larger") != std::string::npos);
    CHECK(fixture.submitted_turns().empty());
}

TEST_CASE("commands-md: an edited command runs its new text without a restart",
          "[commands_md][hot_reload]") {
    // A command file was parsed once at startup: an edit waited for a
    // restart. Now an invocation re-reads a file whose stamp moved; a broken
    // edit runs nothing and names the command.
    testing::CommandFixture fixture;
    testing::TempDir files;
    commands::CommandRegistry registry;
    auto loaded = WriteAndLoad(files.path(), "ship.md", "---\ndescription: one\n---\nfirst\n");
    for (auto& command : loaded) registry.Register(std::move(command));
    const commands::Command* ship = registry.Find("ship");
    REQUIRE(ship != nullptr);

    REQUIRE(DispatchOne(registry, fixture, "ship", {}).status ==
            commands::CommandResult::Status::kOk);
    std::ofstream(files.path() / "ship.md")
        << "---\ndescription: two\nargs: [target]\n---\nsecond {{ target }}\n";
    const auto edited = DispatchOne(registry, fixture, "ship", {"prod"});
    CAPTURE(edited.message);
    REQUIRE(edited.status == commands::CommandResult::Status::kOk);
    REQUIRE(fixture.submitted_turns().size() == 2);
    CHECK(fixture.submitted_turns()[1] == "second prod\n");
    CHECK(ship->Summary() == "two");
    CHECK(ship->Usage() == "/ship <target>");

    std::ofstream(files.path() / "ship.md") << "Ship $ARGUMENTS now, please.\n";
    const auto broken = DispatchOne(registry, fixture, "ship", {"prod"});
    CHECK(broken.status == commands::CommandResult::Status::kError);
    CHECK(broken.message.rfind("/ship: its command file has an error", 0) == 0);
    CHECK(fixture.submitted_turns().size() == 2);  // nothing ran
    CHECK(ship->Summary() == "two");               // the listing keeps the last good one

    std::filesystem::remove(files.path() / "ship.md");
    const auto gone = DispatchOne(registry, fixture, "ship", {"prod"});
    CHECK(gone.status == commands::CommandResult::Status::kError);
    CHECK(gone.message.find("removed") != std::string::npos);
}

TEST_CASE("commands-md: a rescan adds and drops global commands, reporting each",
          "[commands_md][hot_reload]") {
    testing::TempDir files;
    std::ofstream(files.path() / "keep.md") << "keep\n";
    std::ofstream(files.path() / "edit.md") << "edit\n";
    std::ofstream(files.path() / "drop.md") << "drop\n";
    const std::vector<CommandDir> dirs{{files.path(), true}};
    commands::CommandRegistry registry;
    GlobalCommandSet global(registry.OpenReplaceable("commands-md"), dirs);

    auto report = global.Refresh();
    CHECK(report.changed ==
          std::vector<std::string>{"/drop added", "/edit added", "/keep added"});
    CHECK(report.problems.empty());

    std::ofstream(files.path() / "edit.md") << "edited text\n";
    std::filesystem::remove(files.path() / "drop.md");
    std::ofstream(files.path() / "new.md") << "new\n";
    report = global.Refresh();
    CHECK(report.changed ==
          std::vector<std::string>{"/new added", "/drop removed", "/edit re-read"});
    CHECK(report.problems.empty());
    const auto replaceable = registry.Snapshot();
    CHECK(commands::FindEffective(registry, replaceable, nullptr, "new") != nullptr);
    CHECK(commands::FindEffective(registry, replaceable, nullptr, "drop") == nullptr);

    // Taken once.
    report = global.Refresh();
    CHECK(report.changed.empty());
}

TEST_CASE("commands-md: an unchanged directory is not rescanned", "[commands_md][hot_reload]") {
    testing::TempDir files;
    std::ofstream(files.path() / "ship.md") << "ship\n";
    const std::vector<CommandDir> dirs{{files.path(), true}};
    commands::CommandRegistry registry;
    auto& set = registry.OpenReplaceable("commands-md");
    GlobalCommandSet global(set, dirs);
    (void)global.Refresh();
    const auto* before = set.Current().get();

    const auto report = global.Refresh();
    CHECK(report.changed.empty());
    CHECK(set.Current().get() == before);  // the same set: nothing was loaded

    std::ofstream(files.path() / "deploy.md") << "deploy\n";
    (void)global.Refresh();
    CHECK(set.Current().get() != before);
}

TEST_CASE("commands-md: a global file named like a built-in is left out, and says so",
          "[commands_md][hot_reload]") {
    testing::TempDir files;
    std::ofstream(files.path() / "help.md") << "my help\n";
    const std::vector<CommandDir> dirs{{files.path(), true}};
    commands::CommandRegistry registry;
    registry.SetAttribution("commands-core");
    registry.Register(std::make_unique<FixedCommand>("help"));
    registry.ClearAttribution();
    GlobalCommandSet global(registry.OpenReplaceable("commands-md"), dirs);

    auto report = global.Refresh();
    CHECK(report.changed.empty());
    REQUIRE(report.problems.size() == 1);
    CHECK(report.problems[0] ==
          "/help is not loaded: plugin 'commands-core' has that name and runs instead; "
          "rename the file or alias it");
    // A standing problem is reported until fixed; an edit to the left-out
    // file is no "re-read".
    std::ofstream(files.path() / "help.md") << "my longer help\n";
    report = global.Refresh();
    CHECK(report.changed.empty());
    CHECK(report.problems.size() == 1);
}

TEST_CASE("commands-md: a rescan names an aliased command by its alias",
          "[commands_md][hot_reload]") {
    testing::TempDir files;
    std::ofstream(files.path() / "ship.md") << "ship\n";
    const std::vector<CommandDir> dirs{{files.path(), true}};
    commands::CommandRegistry registry;
    registry.SetAliases({{"commands-md.ship", "deploy"}});
    GlobalCommandSet global(registry.OpenReplaceable("commands-md"), dirs);
    CHECK(global.Refresh().changed == std::vector<std::string>{"/deploy added"});
    std::ofstream(files.path() / "ship.md") << "ship, edited\n";
    CHECK(global.Refresh().changed == std::vector<std::string>{"/deploy re-read"});
}

TEST_CASE("commands-md: a fix is seen even when it keeps the broken file's stamp",
          "[commands_md][hot_reload][regression]") {
    // The stamp is mtime and size: a fix at the same size within one mtime
    // tick looked unchanged, and the command kept refusing.
    testing::TempDir files;
    const auto path = files.path() / "ship.md";
    std::ofstream(path) << "first\n";
    auto loaded = LoadCommands({{files.path(), true}});
    REQUIRE(loaded.size() == 1);
    const auto when = std::filesystem::last_write_time(path);

    // Both the same length, both stamped `when`.
    std::ofstream(path) << "$ARGUMENTS\n";
    std::filesystem::last_write_time(path, when + std::chrono::seconds(1));
    CHECK_FALSE(RefreshCommand(*loaded[0])->error.empty());
    std::ofstream(path) << "fixed ok\n";
    std::filesystem::last_write_time(path, when + std::chrono::seconds(1));
    const auto fixed = RefreshCommand(*loaded[0]);
    CHECK(fixed->error.empty());
    CHECK(fixed->reread);
}

TEST_CASE("commands-md: the reload refresh says why a file broken at startup is not loaded",
          "[commands_md][hot_reload]") {
    testing::TempDir files;
    std::ofstream(files.path() / "bad.md") << "Review $ARGUMENTS.\n";
    const std::vector<CommandDir> dirs{{files.path(), true}};
    REQUIRE(LoadCommands(dirs).empty());
    commands::CommandRegistry registry;
    GlobalCommandSet global(registry.OpenReplaceable("commands-md"), dirs);
    auto report = global.Refresh();
    REQUIRE(report.problems.size() == 1);
    CHECK(report.problems[0].rfind("/bad is not loaded: ", 0) == 0);
    CHECK(report.problems[0].find("write {{ args }}") != std::string::npos);

    // Fixed, it loads at the next rescan.
    std::ofstream(files.path() / "bad.md") << "Review {{ args }}.\n";
    report = global.Refresh();
    CHECK(report.problems.empty());
    CHECK(report.changed == std::vector<std::string>{"/bad added"});
}

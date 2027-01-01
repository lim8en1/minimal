// The client's command line.
//
// Untested until now, which is how three defects lived in twenty lines of
// argv loop. All three were silent, and they compounded: the prompt flag of
// the time, given before `--server unix:///tmp/x.sock "read the file"`, sent
// the model the prompt "--server", dropped the target, dropped the real
// prompt, and then reported that it could not reach the DEFAULT socket. Each
// symptom pointed away from the cause.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <catch2/interfaces/catch_interfaces_testcase.hpp>
#include <catch2/internal/catch_context.hpp>
#include <catch2/internal/catch_test_case_registry_impl.hpp>
#include <catch2/catch_test_case_info.hpp>

#include "minimal/client/cli_args.hpp"

using namespace minimal::client;

namespace {

ParsedArgs Parse(std::vector<const char*> args) {
    args.insert(args.begin(), "minimal");
    return ParseArgs(static_cast<int>(args.size()), args.data());
}

}  // namespace

TEST_CASE("a value-taking flag does not swallow the next flag as its value",
          "[client_args][invariant]") {
    // THE BUG, in the order it was actually typed. Nothing here is exotic --
    // putting the flag that says where the server is next is the obvious way
    // to write it.
    const auto parsed =
        Parse({"run", "--agent", "--server", "unix:///tmp/x.sock", "read the file"});

    REQUIRE(parsed.action == ParsedArgs::Action::Error);
    CHECK(parsed.error.find("--server") != std::string::npos);
    // The message has to carry the fix, not just the complaint: the reason this
    // took a while to spot is that every symptom pointed somewhere else.
    // ...and the fix has to be one the parser accepts.
    CHECK(parsed.error.find("--agent=--server") != std::string::npos);
    const auto hinted = Parse({"run", "--agent=--server", "--server", "unix:///tmp/x.sock", "x"});
    REQUIRE(hinted.action == ParsedArgs::Action::Headless);
    CHECK(hinted.headless.agent_preset == "--server");
}

TEST_CASE("run's prompt is a positional, flags before it or after", "[client_args][run]") {
    const auto after = Parse({"run", "read the file", "--server", "unix:///tmp/x.sock"});
    REQUIRE(after.action == ParsedArgs::Action::Headless);
    CHECK(after.run);
    CHECK(after.headless.prompt == "read the file");
    CHECK(after.headless.server == "unix:///tmp/x.sock");

    const auto before = Parse({"run", "--server", "unix:///tmp/x.sock", "read the file"});
    REQUIRE(before.action == ParsedArgs::Action::Headless);
    CHECK(before.headless.prompt == "read the file");
    CHECK(before.headless.server == "unix:///tmp/x.sock");
}

TEST_CASE("the common flags go before the mode word or after it", "[client_args][run]") {
    // --server, --no-autospawn, --allow-version-mismatch, --workdir, --agent
    // and --model mean the same in either place.
    const std::vector<const char*> common = {"--server",  "unix:///tmp/x.sock", "--no-autospawn",
                                             "--allow-version-mismatch", "--workdir", "w",
                                             "--agent",   "plan", "--model", "local/qwen4"};
    std::vector<const char*> ahead = common;
    ahead.insert(ahead.end(), {"run", "hi"});
    std::vector<const char*> behind = {"run", "hi"};
    behind.insert(behind.end(), common.begin(), common.end());
    for (const auto& args : {ahead, behind}) {
        const auto parsed = Parse(args);
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.prompt == "hi");
        CHECK(parsed.headless.server == "unix:///tmp/x.sock");
        CHECK_FALSE(parsed.headless.autospawn);
        CHECK(parsed.headless.allow_version_mismatch);
        CHECK(parsed.workdir == "w");
        CHECK(parsed.headless.agent_preset == "plan");
        CHECK(parsed.headless.model == "local/qwen4");
    }
    // The TUI takes them all too.
    const auto tui = Parse(common);
    REQUIRE(tui.action == ParsedArgs::Action::Tui);
    CHECK_FALSE(tui.run);
    CHECK(tui.headless.agent_preset == "plan");
    CHECK(tui.headless.model == "local/qwen4");
    CHECK_FALSE(tui.headless.autospawn);
}

TEST_CASE("the old prompt flag is an unknown flag", "[client_args][run]") {
    // Pre-2.0, no alias: `minimal run` replaced it.
    for (const auto& args : {std::vector<const char*>{"-p", "hi"},
                             std::vector<const char*>{"--print", "hi"},
                             std::vector<const char*>{"--print=hi"},
                             std::vector<const char*>{"run", "-p", "hi"},
                             std::vector<const char*>{"run", "-p=hi"},
                             std::vector<const char*>{"-phi"}}) {
        const auto parsed = Parse(args);
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.rfind("unexpected argument: -", 0) == 0);
        // A 1.1 script is told what replaced it -- not to quote it as a prompt.
        CHECK(parsed.error.find("-p was replaced by `minimal run PROMPT`") != std::string::npos);
        CHECK(parsed.error.find("minimal run --") == std::string::npos);
    }
}

TEST_CASE("an unrecognised argument is an error, not a shrug", "[client_args][invariant]") {
    // Silently dropping these is what let the case above stay quiet: the
    // swallowed target and the real prompt both landed here and vanished.
    SECTION("a second prompt: one prompt per run, quoted") {
        const auto parsed = Parse({"run", "hello", "extra-thing"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("extra-thing") != std::string::npos);
        CHECK(parsed.error.find("one prompt") != std::string::npos);
    }

    SECTION("a misspelled flag") {
        const auto parsed = Parse({"run", "hello", "--serverr", "unix:///tmp/x.sock"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("--serverr") != std::string::npos);
    }

    SECTION("a prompt without the mode word points at it") {
        const auto parsed = Parse({"fix the parser"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("unexpected argument: fix the parser") != std::string::npos);
        CHECK(parsed.error.find("minimal run 'fix the parser'") != std::string::npos);
    }

    SECTION("a subcommand behind a TUI flag says it goes first") {
        const auto parsed = Parse({"--workdir", "/tmp", "sessions", "list"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("minimal sessions goes first") != std::string::npos);
        CHECK(parsed.error.find("minimal run 'sessions'") == std::string::npos);
    }

    SECTION("a dash-leading word in run's prompt slot says where it goes") {
        const auto parsed = Parse({"run", "-v"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("minimal run -- '-v'") != std::string::npos);
        // One that merely starts like the old flag is a prompt here too.
        const auto please = Parse({"run", "-please"});
        REQUIRE(please.action == ParsedArgs::Action::Error);
        CHECK(please.error.find("minimal run -- '-please'") != std::string::npos);
        CHECK(please.error.find("-p was replaced") == std::string::npos);
    }
}

TEST_CASE("a dash-leading prompt is still expressible, after --", "[client_args][run]") {
    // The cost of rejecting flag-shaped tokens positionally. If this did not
    // work the rule would be a bug of its own -- "-v" is a plausible prompt.
    const auto parsed = Parse({"run", "--max-steps", "2", "--", "--this is the prompt"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.prompt == "--this is the prompt");
    CHECK(parsed.headless.max_steps == 2);

    SECTION("after --, a lone dash and a leading slash are text") {
        const auto dash = Parse({"run", "--", "-"});
        REQUIRE(dash.action == ParsedArgs::Action::Headless);
        CHECK_FALSE(dash.headless.prompt_from_stdin);
        CHECK(dash.headless.prompt == "-");
        const auto slash = Parse({"run", "--", "/some/path"});
        REQUIRE(slash.action == ParsedArgs::Action::Headless);
        CHECK(slash.headless.prompt == "/some/path");
        CHECK_FALSE(slash.headless.command.has_value());
    }
    SECTION("the minimal-headless skill tells an agent what a leading slash does") {
        // An agent scripting `minimal run` learns the CLI from the skill: a
        // `/`-leading prompt it was not told about runs as a slash command.
        const auto command = Parse({"run", "/x the parser"});
        REQUIRE(command.action == ParsedArgs::Action::Headless);
        CHECK(command.headless.command.has_value());
        std::ifstream in(std::filesystem::path(MINIMAL_BUNDLED_DIR) / "skills" /
                         "minimal-headless" / "SKILL.md");
        std::string skill((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::replace(skill.begin(), skill.end(), '\n', ' ');
        CHECK(skill.find("one starting with `/` runs as a slash command") != std::string::npos);
        CHECK(skill.find("`minimal run -- \"/x ...\"`") != std::string::npos);
    }
    SECTION("after --, a flag-shaped token is a second prompt, not a flag") {
        const auto parsed = Parse({"run", "--", "x", "--max-steps"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.rfind("unexpected argument: --max-steps\nminimal run takes one prompt",
                                 0) == 0);
    }
    SECTION("-- is run's: the TUI has no prompt to end its flags for") {
        CHECK(Parse({"--"}).error.rfind("unexpected argument: --", 0) == 0);
        // Ahead of the mode word it ends the flags, so `run` after it is
        // the TUI's stray word, not the mode.
        const auto ahead = Parse({"--", "run", "x"});
        REQUIRE(ahead.action == ParsedArgs::Action::Error);
        CHECK_FALSE(ahead.run);
    }
}

TEST_CASE("the flag=value form works for every value-taking flag", "[client_args]") {
    const auto parsed =
        Parse({"run", "hi", "--server=unix:///tmp/x.sock", "--agent=plan",
               "--output-format=jsonl"});

    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.prompt == "hi");
    CHECK(parsed.headless.server == "unix:///tmp/x.sock");
    CHECK(parsed.headless.agent_preset == "plan");
    CHECK(parsed.headless.jsonl);
}

TEST_CASE("the workdir flag names the directory to run in, for every action but --resume",
          "[client_args][workdir]") {
    SECTION("with run, either form") {
        CHECK(Parse({"--workdir", "this/task", "run", "hi"}).workdir == "this/task");
        const auto parsed = Parse({"run", "hi", "--workdir=this/task"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.workdir == "this/task");
    }
    SECTION("the TUI takes it too") {
        CHECK(Parse({"--workdir", "x"}).action == ParsedArgs::Action::Tui);
    }
    SECTION("an empty value is refused") {
        CHECK(Parse({"--workdir=", "run", "hi"}).action == ParsedArgs::Action::Error);
    }
    SECTION("a resumed session keeps its own project root") {
        for (const auto& args : {std::vector<const char*>{"--workdir", "x", "--resume", "01ABC"},
                                 std::vector<const char*>{"run", "--workdir", "x", "--resume",
                                                          "01ABC", "hi"}}) {
            const auto parsed = Parse(args);
            REQUIRE(parsed.action == ParsedArgs::Action::Error);
            CHECK(parsed.error.find("--resume") != std::string::npos);
        }
    }
}

TEST_CASE("a flag at the end of the line reports the missing value", "[client_args]") {
    const auto parsed = Parse({"run", "hi", "--agent"});
    REQUIRE(parsed.action == ParsedArgs::Action::Error);
    CHECK(parsed.error.find("needs a value") != std::string::npos);
}

TEST_CASE("run needs one non-empty prompt", "[client_args][run]") {
    const auto none = Parse({"run"});
    REQUIRE(none.action == ParsedArgs::Action::Error);
    CHECK(none.run);
    CHECK(none.error.find("minimal run needs a prompt") != std::string::npos);
    CHECK(Parse({"run", "--agent", "plan"}).action == ParsedArgs::Action::Error);
    CHECK(Parse({"run", "--resume", "01S"}).action == ParsedArgs::Action::Error);
    const auto empty = Parse({"run", ""});
    REQUIRE(empty.action == ParsedArgs::Action::Error);
    CHECK(empty.error.find("non-empty") != std::string::npos);
    CHECK(Parse({"run", "--", ""}).action == ParsedArgs::Action::Error);
    // The word "run" after the mode word is a prompt like any other.
    const auto word = Parse({"run", "run"});
    REQUIRE(word.action == ParsedArgs::Action::Headless);
    CHECK(word.headless.prompt == "run");
}

TEST_CASE("the server flag accepts what the listen flag accepts", "[client_args][invariant]") {
    // The asymmetry that made this a trap: `minimal-server --listen` takes a
    // bare filesystem path, so the obvious pairing --server /tmp/x.sock failed
    // with a gRPC resolver error naming neither flag. Both halves of the pair
    // now accept the same thing.
    SECTION("an absolute path becomes a unix target") {
        CHECK(ResolveServerTarget("/tmp/x.sock") == "unix:///tmp/x.sock");
    }

    SECTION("an explicit target is passed through untouched") {
        CHECK(ResolveServerTarget("unix:///tmp/x.sock") == "unix:///tmp/x.sock");
        CHECK(ResolveServerTarget("dns:///example.internal:9000") ==
              "dns:///example.internal:9000");
    }

    SECTION("host:port is not a path") {
        CHECK(ResolveServerTarget("localhost:9000") == "localhost:9000");
        CHECK(ResolveServerTarget("127.0.0.1:9000") == "127.0.0.1:9000");
    }

    SECTION("a relative socket path is made absolute here, not by gRPC") {
        // gRPC would resolve it against its own notion of the cwd rather than
        // the user's, which is a difference nobody wants to discover at runtime.
        const auto target = ResolveServerTarget("./run/x.sock");
        CHECK(target.rfind("unix:///", 0) == 0);
        CHECK(target.find("/run/x.sock") != std::string::npos);
        CHECK(target.find("./") == std::string::npos);
    }

    SECTION("a relative path with a directory is a path, as --listen takes it") {
        const auto target = ResolveServerTarget("run/x");
        CHECK(target.rfind("unix:///", 0) == 0);
        CHECK(target.ends_with("/run/x"));
        // A ':' in it does not make it host:port.
        CHECK(ResolveServerTarget("run/a:b").ends_with("/run/a:b"));
    }
}

TEST_CASE("a bare --server word is a clean usage error, not an abort",
          "[client_args]") {
    // ResolveServerTarget throws for a non-connectable bare word (it would
    // resolve as DNS and never reach a local socket) -- ParseArgs must turn
    // that into the same Action::Error every other bad flag gets, not let it
    // escape uncaught.
    const auto parsed = Parse({"--server", "myserver"});
    REQUIRE(parsed.action == ParsedArgs::Action::Error);
    CHECK(parsed.error.find("myserver") != std::string::npos);
}

TEST_CASE("no mode word means the TUI, and flags alone do not imply headless", "[client_args]") {
    CHECK(Parse({}).action == ParsedArgs::Action::Tui);
    CHECK(Parse({"--server", "unix:///tmp/x.sock"}).action == ParsedArgs::Action::Tui);
    CHECK_FALSE(Parse({}).run);
}

TEST_CASE("help and version win over everything else", "[client_args]") {
    CHECK(Parse({"--help"}).action == ParsedArgs::Action::Usage);
    CHECK(Parse({"-h"}).action == ParsedArgs::Action::Usage);
    CHECK(Parse({"--version"}).action == ParsedArgs::Action::Version);
    // Even alongside a broken invocation: asking what the flags are is exactly
    // what someone does after getting the arguments wrong.
    CHECK(Parse({"run", "hi", "--version"}).action == ParsedArgs::Action::Version);
    // A contradiction is judged once the line is read: --help ahead of that
    // still answers.
    CHECK(Parse({"run", "hi", "--parent", "01A", "--no-parent", "--help"}).action ==
          ParsedArgs::Action::Usage);
    // And the usage text says how to get back to it.
    CHECK(UsageText().find("-h, --help") != std::string::npos);
    CHECK(RunUsageText().find("-h, --help") != std::string::npos);
    CHECK(WatchUsageText().find("-h, --help") != std::string::npos);
}

TEST_CASE("each mode's help is its own", "[client_args][run]") {
    // `minimal run --help` is run's; ahead of the mode word, the overview's.
    for (const auto& args : {std::vector<const char*>{"run", "--help"},
                             std::vector<const char*>{"run", "-h"},
                             std::vector<const char*>{"--server", "/tmp/x.sock", "run", "hi",
                                                      "--help"}}) {
        const auto parsed = Parse(args);
        REQUIRE(parsed.action == ParsedArgs::Action::Usage);
        CHECK(parsed.run);
    }
    // The line names run wherever --help stands; `--agent run` names a
    // preset, so that line is the TUI's.
    const auto ahead = Parse({"--help", "run"});
    REQUIRE(ahead.action == ParsedArgs::Action::Usage);
    CHECK(ahead.run);
    const auto overview = Parse({"--agent", "run", "--help"});
    REQUIRE(overview.action == ParsedArgs::Action::Usage);
    CHECK_FALSE(overview.run);
    CHECK_FALSE(Parse({"--help"}).run);

    // An error ahead of the word is run's too, so run's usage follows it.
    const auto early = Parse({"--max-steps", "abc", "run", "fix"});
    REQUIRE(early.action == ParsedArgs::Action::Error);
    CHECK(early.run);
    const auto preset = Parse({"--agent", "run"});
    REQUIRE(preset.action == ParsedArgs::Action::Tui);
    CHECK(preset.headless.agent_preset == "run");

    // The overview is short: the modes and the flags they share, each
    // mode's own flags left to its help, which it names.
    const auto usage = UsageText();
    for (const char* mode : {"minimal run", "minimal watch", "minimal sessions", "minimal group",
                             "minimal plugin", "minimal status-bar", "minimal run --help",
                             "minimal watch --help"}) {
        INFO(mode);
        CHECK(usage.find(mode) != std::string::npos);
    }
    // Every verb `minimal group --help` documents is named in the overview.
    const auto group_at = usage.find("minimal group [...]");
    REQUIRE(group_at != std::string::npos);
    const std::string group_line = usage.substr(group_at, usage.find("minimal plugin") - group_at);
    for (const char* verb : {"create", "rename", "title", "options", "add", "finish", "show",
                             "retention", "delete"}) {
        INFO(verb);
        CHECK(group_line.find(verb) != std::string::npos);
    }
    for (const char* flag : {"--server", "--no-autospawn", "--allow-version-mismatch",
                             "--workdir", "--agent", "--model", "--resume", "--version"}) {
        INFO(flag);
        CHECK(usage.find(flag) != std::string::npos);
    }
    for (const char* run_flag : {"--prompt-file", "--output-format", "--max-steps",
                                 "--plugin-option", "--retention", "--group", "--parent",
                                 "--no-parent", "--signals", "--dangerously-bypass",
                                 "Exit codes"}) {
        INFO(run_flag);
        CHECK(usage.find(run_flag) == std::string::npos);
    }

    // Run's lists every flag a run takes, the exit codes and the scripting
    // loop, written the way it runs now.
    const auto run = RunUsageText();
    for (const char* flag : {"--prompt-file PATH", "--resume SESSION_ID", "--output-format FMT",
                             "--max-steps N", "--plugin-option PLUGIN.KEY=VALUE",
                             "--retention CLASS", "--parent ID", "--no-parent", "--group REF",
                             "--signals LIST", "--dangerously-bypass", "--server TARGET",
                             "--no-autospawn", "--allow-version-mismatch", "--workdir DIR",
                             "--agent PRESET", "--model P/M", "minimal run [flags] -",
                             "minimal run [flags] -- TEXT", "Exit codes", "70 internal error",
                             "74 the output was lost",
                             "minimal run \"task\" --output-format jsonl",
                             "minimal run --resume \"$id\""}) {
        INFO(flag);
        CHECK(run.find(flag) != std::string::npos);
    }

    const auto watch = WatchUsageText();
    for (const char* flag : {"minimal watch SESSION_ID", "--output-format FMT", "--server TARGET",
                             "--no-autospawn", "--allow-version-mismatch", "Exit codes",
                             "74 the output was lost"}) {
        INFO(flag);
        CHECK(watch.find(flag) != std::string::npos);
    }
}

TEST_CASE("a run-only flag on the TUI's line is refused by name", "[client_args][run]") {
    // A flag that shapes a headless run would shape nothing in the TUI:
    // refused, naming the mode it belongs to, never ignored.
    const std::vector<std::vector<const char*>> lines = {
        {"--prompt-file", "a.md"},      {"--output-format", "jsonl"}, {"--max-steps", "5"},
        {"--plugin-option", "a.b=1"},   {"--retention", "runs"},      {"--group", "review"},
        {"--parent", "01A"},            {"--no-parent"},              {"--signals", "sessions"},
        {"--dangerously-bypass"},       {"--dangerously-bypass=false"},
    };
    for (const auto& line : lines) {
        const std::string flag(line.front());
        const std::string name = flag.substr(0, flag.find('='));
        INFO(flag);
        const auto parsed = Parse(line);
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK_FALSE(parsed.run);
        CHECK(parsed.error == name + " belongs to `minimal run` (minimal run --help)");
        // Beside a resume as well: still the TUI's line.
        std::vector<const char*> resumed = {"--resume", "01S"};
        resumed.insert(resumed.end(), line.begin(), line.end());
        CHECK(Parse(resumed).error.find(name + " belongs to `minimal run`") != std::string::npos);
        // With the mode word, on either side of it, each one is run's.
        std::vector<const char*> ahead = line;
        ahead.insert(ahead.end(), {"run", "-"});
        std::vector<const char*> behind = {"run", "-"};
        behind.insert(behind.end(), line.begin(), line.end());
        for (const auto& args : {ahead, behind}) {
            const auto ran = Parse(args);
            // --prompt-file beside the stdin prompt is its own refusal.
            if (name == "--prompt-file") {
                CHECK(ran.error.find("cannot be combined with a prompt") != std::string::npos);
            } else {
                CHECK(ran.action == ParsedArgs::Action::Headless);
            }
        }
    }
    // The first one is named.
    CHECK(Parse({"--max-steps", "5", "--signals", "x"}).error.rfind("--max-steps", 0) == 0);
}

TEST_CASE("an unknown --output-format is refused", "[client_args]") {
    const auto parsed = Parse({"run", "hi", "--output-format", "yaml"});
    REQUIRE(parsed.action == ParsedArgs::Action::Error);
    CHECK(parsed.error.find("yaml") != std::string::npos);
}

TEST_CASE("the usage text names both halves of the socket pairing", "[client_args]") {
    // The fix for a trap is only delivered if the person who hits it reads it,
    // and usage is what they see.
    const auto usage = UsageText();
    CHECK(usage.find("--listen") != std::string::npos);
    CHECK(usage.find("--flag=value") != std::string::npos);
}

TEST_CASE("the model flag is validated before a server is contacted", "[client_args]") {
    // The shape is decidable locally, and failing here keeps a typo from
    // presenting as an unreachable server -- which is what the prompt-flag defect above
    // did, and took a while to see for exactly that reason.
    SECTION("a well-formed reference is kept verbatim") {
        const auto parsed = Parse({"run", "hi", "--model", "local/qwen4"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.model == "local/qwen4");
    }

    SECTION("a bare model name is refused, and the message shows the form") {
        const auto parsed = Parse({"run", "hi", "--model", "qwen4"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("<provider>/<model>") != std::string::npos);
        CHECK(parsed.error.find("local/qwen4") != std::string::npos);
    }

    SECTION("half a reference is refused") {
        CHECK(Parse({"run", "hi", "--model", "local/"}).action == ParsedArgs::Action::Error);
        CHECK(Parse({"run", "hi", "--model", "/qwen4"}).action == ParsedArgs::Action::Error);
    }

    SECTION("a nested id is accepted: the first '/' splits, later ones are the model") {
        // Discovered catalogs serve slashy ids (openrouter/anthropic/claude-*).
        // A mis-split ref resolves to nothing server-side and is reported as
        // "unknown model" -- strictness here would only make real refs
        // unaddressable.
        const auto parsed = Parse({"run", "hi", "--model", "a/b/c"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.model == "a/b/c");
    }

    SECTION("no --model leaves it to the preset") {
        CHECK(Parse({"run", "hi"}).headless.model.empty());
    }
}

TEST_CASE("no test case name starts with a dash", "[client_args][meta]") {
    // A NOTE WAS NOT ENOUGH. catch_discover_tests registers each case by passing
    // its name to the binary as an argv token, so a name beginning with '-' is
    // read back as a flag: the suite passes when run directly and fails under
    // ctest, with an error about an unrecognised option rather than about the
    // test. This has now happened twice while writing tests ABOUT argument
    // parsing, which is exactly the kind of thing a comment does not prevent.
    for (const auto& info : Catch::getAllTestCasesSorted(*Catch::getCurrentContext().getConfig())) {
        INFO("test case: " << info.getTestCaseInfo().name);
        CHECK(info.getTestCaseInfo().name.front() != '-');
    }
}

// --- Resume --------------------------------------------------------------------

TEST_CASE("the resume flag carries a session id to a headless turn", "[client_args][resume]") {
    const auto parsed =
        Parse({"run", "what number did I give you?", "--resume", "01ARZ3NDEKTSV4RRFFQ69G5FAV"});

    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.prompt == "what number did I give you?");
    CHECK(parsed.headless.resume_session_id == "01ARZ3NDEKTSV4RRFFQ69G5FAV");
}

TEST_CASE("the resume flag follows the same value rules as every other flag",
          "[client_args][resume]") {
    SECTION("a flag-shaped value is refused") {
        const auto parsed = Parse({"run", "hi", "--resume", "--agent"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("--resume") != std::string::npos);
    }
    SECTION("a missing value at the end of the line") {
        const auto parsed = Parse({"run", "hi", "--resume"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
    }
    SECTION("the flag=value form works") {
        const auto parsed = Parse({"run", "hi", "--resume=01ARZ3NDEKTSV4RRFFQ69G5FAV"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.resume_session_id == "01ARZ3NDEKTSV4RRFFQ69G5FAV");
    }
    SECTION("an empty value is refused") {
        const auto parsed = Parse({"run", "hi", "--resume="});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
    }
}

TEST_CASE("resume without the mode word opens the TUI on the stored session", "[client_args][resume]") {
    // Used to be an error (a resume needed the headless prompt); the TUI startup resume path
    // made the flag meaningful without a prompt: attach to the session when
    // it is live, revive it from the transcript when it is not.
    const auto parsed = Parse({"--resume", "01ARZ3NDEKTSV4RRFFQ69G5FAV"});
    REQUIRE(parsed.action == ParsedArgs::Action::Tui);
    CHECK(parsed.headless.resume_session_id == "01ARZ3NDEKTSV4RRFFQ69G5FAV");
}

TEST_CASE("TUI resume refuses the per-turn override flags", "[client_args][resume]") {
    // A live session the TUI attaches to has no resume request to carry
    // them; /agent and /model in the opened tab do the same job.
    SECTION("--agent") {
        const auto parsed = Parse({"--resume", "01ARZ3", "--agent", "plan"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("--agent") != std::string::npos);
        CHECK(parsed.error.find("belong to `minimal run`") != std::string::npos);
    }
    SECTION("--model") {
        const auto parsed = Parse({"--resume", "01ARZ3", "--model", "local/qwen4"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("--model") != std::string::npos);
        CHECK(parsed.error.find("belong to `minimal run`") != std::string::npos);
    }
}

TEST_CASE("resume and agent flags combine headless: the agent replaces the stored preset", "[client_args][resume]") {
    // The named preset rides the resume request and replaces the stored one
    // durably -- the way back into a session whose preset was deleted.
    const auto parsed = Parse({"run", "hi", "--resume", "01ARZ3", "--agent", "plan"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.resume_session_id == "01ARZ3");
    CHECK(parsed.headless.agent_preset == "plan");
    // --model the same way.
    const auto model = Parse({"run", "--resume", "01ARZ3", "--model", "local/qwen4", "hi"});
    REQUIRE(model.action == ParsedArgs::Action::Headless);
    CHECK(model.headless.model == "local/qwen4");
}

TEST_CASE("the usage text documents --resume", "[client_args][resume]") {
    CHECK(UsageText().find("--resume") != std::string::npos);
}

TEST_CASE("the --signals flag parses a comma-separated list and refuses empties", "[client_args][signals]") {
    const auto parsed = Parse({"run", "watch the builds", "--signals", "ci/build.completed, reminder, sessions"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    const auto& signals = parsed.headless.signals;
    REQUIRE(signals.size() == 3);
    CHECK(signals[0] == "ci/build.completed");
    CHECK(signals[1] == "reminder");
    CHECK(signals[2] == "sessions");

    // Trailing comma: an empty selector, refused rather than skipped.
    const auto trailing = Parse({"run", "x", "--signals", "ci/build.completed,"});
    CHECK(trailing.action == ParsedArgs::Action::Error);
    CHECK(trailing.error.find("empty selector") != std::string::npos);

    // Inline form works, like every value-taking flag.
    const auto inline_form = Parse({"run", "x", "--signals=sessions"});
    REQUIRE(inline_form.action == ParsedArgs::Action::Headless);
    CHECK(inline_form.headless.signals == std::vector<std::string>{"sessions"});
}

TEST_CASE("the --signals flag belongs to run", "[client_args][signals]") {
    const auto parsed = Parse({"--signals", "sessions"});
    REQUIRE(parsed.action == ParsedArgs::Action::Error);
    CHECK(parsed.error.find("--signals belongs to `minimal run`") != std::string::npos);
}

TEST_CASE("the --max-steps flag takes a positive number and belongs to run", "[client_args][max_steps]") {
    const auto parsed = Parse({"run", "x", "--max-steps", "5"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.max_steps == 5);
    CHECK(Parse({"run", "x", "--max-steps=3"}).headless.max_steps == 3);
    for (const char* bad : {"0", "-2", "x", "3x", ""}) {
        const std::string flag = std::string("--max-steps=") + bad;
        const auto refused = Parse({"run", "x", flag.c_str()});
        CHECK(refused.action == ParsedArgs::Action::Error);
    }
    const auto tui = Parse({"--max-steps", "5"});
    REQUIRE(tui.action == ParsedArgs::Action::Error);
    CHECK(tui.error.find("--max-steps belongs to `minimal run`") != std::string::npos);
    CHECK(RunUsageText().find("--max-steps") != std::string::npos);
    // The last round is a nudge with the tools as they were (the cache-safe
    // tier), not a request with tools off; only the one forced request after
    // it may change them.
    CHECK(RunUsageText().find("answer with the tools unchanged") != std::string::npos);
    CHECK(RunUsageText().find("one more request forces it") != std::string::npos);
    CHECK(RunUsageText().find("tools off") == std::string::npos);
}

TEST_CASE("the --plugin-option flag gathers keys per plugin, JSON when it parses",
          "[client_args][plugin_option]") {
    const auto parsed = Parse({"run", "x", "--plugin-option", "cost-tracker.max_usd=5",
                               "--plugin-option=cost-tracker.label=nightly",
                               "--plugin-option", "other.on=true"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    const auto& options = parsed.headless.plugin_options;
    REQUIRE(options.size() == 2);
    CHECK(nlohmann::json::parse(options.at("cost-tracker")) ==
          nlohmann::json{{"max_usd", 5}, {"label", "nightly"}});
    CHECK(nlohmann::json::parse(options.at("other")) == nlohmann::json{{"on", true}});
    for (const char* bad : {"max_usd=5", "cost-tracker.=5", ".k=5", "cost-tracker.max_usd"}) {
        const auto refused = Parse({"run", "x", "--plugin-option", bad});
        CHECK(refused.action == ParsedArgs::Action::Error);
    }
    CHECK(Parse({"--plugin-option", "a.b=1"}).action == ParsedArgs::Action::Error);
    // Invalid UTF-8 is repaired, not thrown out of the parser.
    const auto latin1 = Parse({"run", "x", "--plugin-option", "p.label=caf\xe9"});
    REQUIRE(latin1.action == ParsedArgs::Action::Headless);
    CHECK(nlohmann::json::parse(latin1.headless.plugin_options.at("p")).at("label").is_string());
    CHECK(RunUsageText().find("--plugin-option") != std::string::npos);
}

TEST_CASE("AddPluginOption: the shared PLUGIN.KEY=VALUE parser, and --unset's PLUGIN.KEY",
          "[client_args][plugin_option]") {
    std::map<std::string, std::string> options;
    std::string error;
    REQUIRE(AddPluginOption("cost-tracker.group_max_usd=20", options, error));
    REQUIRE(AddPluginOption("cost-tracker.label", options, error, /*unset=*/true));
    CHECK(nlohmann::json::parse(options.at("cost-tracker")) ==
          nlohmann::json{{"group_max_usd", 20}, {"label", nullptr}});
    for (const char* bad : {"cost-tracker.k=1", "cost-tracker.", ".k", "nodot"}) {
        CHECK_FALSE(AddPluginOption(bad, options, error, /*unset=*/true));
    }
    CHECK(error.find("wants PLUGIN.KEY") != std::string::npos);
    CHECK_FALSE(AddPluginOption("cost-tracker.k", options, error));
    CHECK(error.find("wants PLUGIN.KEY=VALUE") != std::string::npos);
}

TEST_CASE("boolean flags take =true and =false, and nothing else", "[client_args]") {
    // --dangerously-bypass=false used to DISCARD the inline value and enable
    // the bypass anyway: the one direction where silence is dangerous.
    CHECK_FALSE(Parse({"run", "hi"}).headless.bypass);
    CHECK(Parse({"run", "hi", "--dangerously-bypass"}).headless.bypass);
    CHECK(Parse({"run", "hi", "--dangerously-bypass=true"}).headless.bypass);
    const auto off = Parse({"run", "hi", "--dangerously-bypass=false"});
    REQUIRE(off.action == ParsedArgs::Action::Headless);
    CHECK_FALSE(off.headless.bypass);
    CHECK(Parse({"run", "hi", "--no-autospawn=false"}).headless.autospawn);
    CHECK_FALSE(Parse({"run", "hi", "--no-autospawn=true"}).headless.autospawn);
    CHECK_FALSE(Parse({"run", "hi", "--no-parent=false"}).headless.no_parent);
    for (const char* bad : {"--dangerously-bypass=yes", "--no-autospawn=1", "--no-parent=",
                            "--allow-version-mismatch=no"}) {
        INFO(bad);
        const auto refused = Parse({"run", "hi", bad});
        REQUIRE(refused.action == ParsedArgs::Action::Error);
        CHECK(refused.error.find("expects true or false") != std::string::npos);
    }
}

TEST_CASE("auto-spawn defaults on and --no-autospawn turns it off", "[client_args]") {
    CHECK(Parse({"run", "hi"}).headless.autospawn);
    const auto off = Parse({"run", "hi", "--no-autospawn"});
    REQUIRE(off.action == ParsedArgs::Action::Headless);
    CHECK_FALSE(off.headless.autospawn);

    // The flag exists so a script never blocks on a startup: the usage text has
    // to be where they find it.
    CHECK(UsageText().find("--no-autospawn") != std::string::npos);
}

TEST_CASE("a build mismatch refuses by default; --allow-version-mismatch overrides",
          "[client_args]") {
    CHECK_FALSE(Parse({}).headless.allow_version_mismatch);
    CHECK(Parse({"--allow-version-mismatch"}).headless.allow_version_mismatch);
    CHECK(Parse({"run", "hi", "--allow-version-mismatch"}).headless.allow_version_mismatch);
    CHECK_FALSE(
        Parse({"--allow-version-mismatch=false"}).headless.allow_version_mismatch);
    // The refusal names the flag; the usage text has to know it too.
    CHECK(UsageText().find("--allow-version-mismatch") != std::string::npos);
}

// --- Session management flags ------------------------------------------------------

TEST_CASE("the --list-sessions flag is gone: `minimal sessions list` replaces it", "[client_args][list]") {
    // Pre-2.0, no shim: the flag is an unknown argument like any other.
    CHECK(Parse({"--list-sessions"}).action == ParsedArgs::Action::Error);
    CHECK(Parse({"--all-dirs"}).action == ParsedArgs::Action::Error);
    CHECK(Parse({"run", "hi", "--output-format", "json"}).action == ParsedArgs::Action::Error);
    CHECK(UsageText().find("--list-sessions") == std::string::npos);
    CHECK(UsageText().find("minimal sessions") != std::string::npos);
    CHECK(UsageText().find("minimal group") != std::string::npos);
}

namespace {

std::optional<SubcommandLine> Subcommand(std::vector<const char*> args) {
    args.insert(args.begin(), "minimal");
    return FindSubcommand(static_cast<int>(args.size()), args.data());
}

}  // namespace

TEST_CASE("sessions and group take their common flags ahead of the name too",
          "[client_args][sessions]") {
    // `minimal --no-autospawn sessions list` was refused ("unexpected
    // argument: sessions") while the same flag after the command worked.
    using Args = std::vector<std::string>;
    auto line = Subcommand({"--no-autospawn", "sessions", "list"});
    REQUIRE(line);
    CHECK(line->name == "sessions");
    CHECK(line->args == Args{"list", "--no-autospawn"});

    // Both, either spelling of --server, behind the command word -- so one
    // repeated after it is read last and wins.
    line = Subcommand({"--server", "unix:///a.sock", "--no-autospawn", "group", "show", "g",
                       "--server=unix:///b.sock"});
    REQUIRE(line);
    CHECK(line->name == "group");
    CHECK(line->args == Args{"show", "--server", "unix:///a.sock", "--no-autospawn", "g",
                             "--server=unix:///b.sock"});
    line = Subcommand({"--server=unix:///a.sock", "sessions", "show", "01ID", "--json"});
    REQUIRE(line);
    CHECK(line->args == Args{"show", "--server=unix:///a.sock", "01ID", "--json"});

    // The order that always worked is unchanged.
    line = Subcommand({"sessions", "list", "--no-autospawn"});
    REQUIRE(line);
    CHECK(line->args == Args{"list", "--no-autospawn"});
    // No command word: its usage, the flags change nothing.
    line = Subcommand({"--no-autospawn", "sessions"});
    REQUIRE(line);
    CHECK(line->args.empty());
    line = Subcommand({"--no-autospawn", "sessions", "--help"});
    REQUIRE(line);
    CHECK(line->args.front() == "--help");

    // watch dials too. It has no command word, and its own flags may come
    // before its session id: the common flags go first, splitting none of
    // them from its value.
    line = Subcommand({"--no-autospawn", "watch", "01ID", "--output-format", "jsonl"});
    REQUIRE(line);
    CHECK(line->name == "watch");
    CHECK(line->args == Args{"--no-autospawn", "01ID", "--output-format", "jsonl"});
    line = Subcommand({"--server", "/tmp/x.sock", "watch", "--output-format", "jsonl", "01ID",
                       "--server=/tmp/y.sock"});
    REQUIRE(line);
    CHECK(line->args == Args{"--server", "/tmp/x.sock", "--output-format", "jsonl", "01ID",
                             "--server=/tmp/y.sock"});
    // ...and takes --allow-version-mismatch, ahead of it as after it.
    line = Subcommand({"--allow-version-mismatch", "--server=/tmp/x.sock", "watch", "01ID"});
    REQUIRE(line);
    CHECK(line->args == Args{"--allow-version-mismatch", "--server=/tmp/x.sock", "01ID"});
    // A --server with no usable value is not a common flag: the line is
    // left to ParseArgs, which names it.
    CHECK_FALSE(Subcommand({"--server", "--no-autospawn", "watch", "01ID"}));
    CHECK_FALSE(Subcommand({"--server"}));
}

TEST_CASE("a subcommand is named only where one can stand", "[client_args][sessions]") {
    // The main command line keeps everything that is not a subcommand.
    CHECK_FALSE(Subcommand({}));
    CHECK_FALSE(Subcommand({"run", "sessions"}));            // a prompt
    CHECK_FALSE(Subcommand({"--server", "/tmp/x.sock", "run", "hi"}));   // run is ParseArgs'
    CHECK_FALSE(Subcommand({"--server", "sessions", "list"}));   // the target's value
    CHECK_FALSE(Subcommand({"--agent", "main", "sessions", "list"}));   // not a common flag
    CHECK_FALSE(Subcommand({"--no-autospawn"}));
    // plugin and status-bar take no common flags: ParseArgs names the stray one.
    CHECK(Subcommand({"plugin", "list"}));
    CHECK(Subcommand({"status-bar"}));
    CHECK_FALSE(Subcommand({"--no-autospawn", "plugin", "list"}));
    CHECK(Parse({"--no-autospawn", "plugin", "list"}).action == ParsedArgs::Action::Error);
}

TEST_CASE("the --parent, --no-parent, --group and --retention flags shape a headless run",
          "[client_args][sessions]") {
    const auto parsed = Parse({"run", "hi", "--parent", "01LAUNCHER", "--group", "new:review",
                               "--retention", "runs"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.parent_session_id == "01LAUNCHER");
    CHECK(parsed.headless.group == "new:review");
    CHECK(parsed.headless.retention_class == "runs");
    CHECK(Parse({"run", "hi", "--no-parent"}).headless.no_parent);

    SECTION("--parent and --no-parent contradict") {
        CHECK(Parse({"run", "hi", "--parent", "01A", "--no-parent"}).action ==
              ParsedArgs::Action::Error);
    }
    SECTION("they belong to run") {
        for (const auto& args : std::vector<std::vector<const char*>>{
                 {"--parent", "01A"}, {"--group", "x"}, {"--retention", "runs"},
                 {"--no-parent"}}) {
            CHECK(Parse(args).action == ParsedArgs::Action::Error);
        }
    }
    SECTION("a resume keeps its link and class, and can only name its own group") {
        // --parent would change the stored link: refused.
        const auto relinked = Parse({"run", "--resume", "01S", "go", "--parent", "01A"});
        CHECK(relinked.action == ParsedArgs::Action::Error);
        CHECK(relinked.error.find("--parent cannot be combined with --resume") !=
              std::string::npos);
        // --no-parent asks for what a resume already does (no link from the
        // environment): accepted, as on a fresh run -- a helper may pass it
        // on both paths.
        const auto unlinked = Parse({"run", "--resume", "01S", "go", "--no-parent"});
        REQUIRE(unlinked.action == ParsedArgs::Action::Headless);
        CHECK(unlinked.headless.no_parent);
        CHECK(unlinked.headless.resume_session_id == "01S");
        CHECK(Parse({"run", "--resume", "01S", "go", "--parent", "01A", "--no-parent"}).action ==
              ParsedArgs::Action::Error);
        CHECK(Parse({"run", "--resume", "01S", "go", "--retention", "runs"}).action ==
              ParsedArgs::Action::Error);
        CHECK(Parse({"run", "--resume", "01S", "go", "--group", "new:x"}).action ==
              ParsedArgs::Action::Error);
        const auto joined = Parse({"run", "--resume", "01S", "go", "--group", "review"});
        REQUIRE(joined.action == ParsedArgs::Action::Headless);
        CHECK(joined.headless.group == "review");
    }
    SECTION("a NAME@DIR path is resolved like --workdir, names and ids pass through") {
        CHECK(Parse({"run", "hi", "--group", "01ARZ3NDEKTSV4RRFFQ69G5FAV"}).headless.group ==
              "01ARZ3NDEKTSV4RRFFQ69G5FAV");
        const auto qualified = Parse({"run", "hi", "--group", "review@/tmp/../tmp"});
        const auto expected =
            "review@" + std::filesystem::weakly_canonical("/tmp").string();
        CHECK(qualified.headless.group == expected);
        CHECK(Parse({"run", "hi", "--group", "new:review@/tmp"}).headless.group ==
              "new:review@" + std::filesystem::weakly_canonical("/tmp").string());
    }
}

TEST_CASE("ParseDurationSeconds reads m, h, d and w", "[client_args][sessions]") {
    CHECK(ParseDurationSeconds("90m") == std::optional<std::int64_t>(5400));
    CHECK(ParseDurationSeconds("2w") == std::optional<std::int64_t>(14 * 86400));
    CHECK_FALSE(ParseDurationSeconds("7"));
    CHECK_FALSE(ParseDurationSeconds("x7d"));
    CHECK_FALSE(ParseDurationSeconds("-1d"));
}

TEST_CASE("a run prompt with invalid UTF-8 is sanitized, not sent raw",
          "[client_args][invariant]") {
    // "caf\xE9" -- 0xE9 alone (Latin-1 'e') is not a valid UTF-8 lead byte for
    // a 1-byte sequence and has no continuation byte following: malformed.
    // CreateSessionRequest.name/RunTurn's prompt are proto3 strings the
    // SERVER rejects outright on invalid UTF-8 -- sanitize here instead of a
    // confusing INTERNAL error deep in the turn.
    const auto parsed = Parse({"run", "caf\xE9"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.prompt == "caf\xEF\xBF\xBD");
}

TEST_CASE("a bare dash prompt reads stdin; after -- it is the literal text",
          "[client_args][stdin]") {
    SECTION("bare dash") {
        const auto parsed = Parse({"run", "-", "--agent", "extract"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.prompt_from_stdin);
        CHECK(parsed.headless.prompt.empty());
        CHECK_FALSE(parsed.headless.command.has_value());
    }
    SECTION("after -- it is text") {
        const auto parsed = Parse({"run", "--", "-"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK_FALSE(parsed.headless.prompt_from_stdin);
        CHECK(parsed.headless.prompt == "-");
    }
    SECTION("stdin is the run's one prompt") {
        const auto parsed = Parse({"run", "-", "hello"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("one prompt") != std::string::npos);
    }
}

TEST_CASE("a prompt file (--prompt-file) is a headless prompt", "[client_args][prompt_file]") {
    SECTION("headless, the path resolved against where minimal started") {
        const auto parsed = Parse({"run", "--prompt-file", "briefs/a.json", "--agent",
                                   "review-node", "--output-format", "result", "--workdir",
                                   "elsewhere"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.prompt_file ==
              (std::filesystem::current_path() / "briefs/a.json").lexically_normal().string());
        CHECK(parsed.headless.prompt.empty());
        CHECK_FALSE(parsed.headless.prompt_from_stdin);
        CHECK_FALSE(parsed.headless.command.has_value());
        CHECK(parsed.headless.result_only);
    }
    SECTION("with --resume") {
        const auto parsed = Parse({"run", "--resume", "01X", "--prompt-file=/tmp/next.md"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.prompt_file == "/tmp/next.md");
        CHECK(parsed.headless.resume_session_id == "01X");
    }
    SECTION("not with a prompt, in either order") {
        using Line = std::vector<const char*>;
        for (const auto& args : {Line{"run", "x", "--prompt-file", "a"},
                                 Line{"run", "--prompt-file", "a", "-"},
                                 Line{"run", "--prompt-file", "a", "--", "x"}}) {
            const auto parsed = Parse(args);
            REQUIRE(parsed.action == ParsedArgs::Action::Error);
            CHECK(parsed.error.find("cannot be combined with a prompt") != std::string::npos);
        }
    }
    SECTION("once: a second one does not replace the first") {
        const auto parsed = Parse({"run", "--prompt-file", "a", "--prompt-file", "/etc/passwd"});
        REQUIRE(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("twice") != std::string::npos);
    }
    SECTION("needs a path") {
        CHECK(Parse({"run", "--prompt-file"}).action == ParsedArgs::Action::Error);
        CHECK(Parse({"run", "--prompt-file="}).action == ParsedArgs::Action::Error);
    }
    SECTION("documented") {
        CHECK(RunUsageText().find("--prompt-file PATH") != std::string::npos);
    }
}

TEST_CASE("output-format result is a turn format", "[client_args][result]") {
    SECTION("accepted on a turn") {
        const auto parsed = Parse({"run", "-", "--output-format", "result"});
        REQUIRE(parsed.action == ParsedArgs::Action::Headless);
        CHECK(parsed.headless.result_only);
        CHECK_FALSE(parsed.headless.jsonl);
    }
    SECTION("documented with its exit codes") {
        const auto usage = RunUsageText();
        CHECK(usage.find("result") != std::string::npos);
        CHECK(usage.find("65") != std::string::npos);
        CHECK(usage.find("minimal run [flags] -") != std::string::npos);
    }
}

TEST_CASE("a run prompt starting with / is a command", "[client_args][run]") {
    const auto command = Parse({"run", "/help"});
    REQUIRE(command.action == ParsedArgs::Action::Headless);
    REQUIRE(command.headless.command.has_value());
    CHECK(command.headless.command->name == "help");
    // A lone slash is text, as before.
    const auto slash = Parse({"run", "/"});
    REQUIRE(slash.action == ParsedArgs::Action::Headless);
    CHECK_FALSE(slash.headless.command.has_value());
}

TEST_CASE("the last --output-format wins", "[client_args]") {
    // Each format set its own flag and cleared none, so an earlier choice
    // survived a later one: jsonl stayed on under a later text.
    const auto text = Parse({"run", "hi", "--output-format", "jsonl", "--output-format", "text"});
    REQUIRE(text.action == ParsedArgs::Action::Headless);
    CHECK_FALSE(text.headless.jsonl);
    CHECK_FALSE(text.headless.result_only);

    const auto result =
        Parse({"run", "hi", "--output-format", "jsonl", "--output-format", "result"});
    REQUIRE(result.action == ParsedArgs::Action::Headless);
    CHECK(result.headless.result_only);
    CHECK_FALSE(result.headless.jsonl);
}

TEST_CASE("an empty --server or --agent is refused, not read as the default",
          "[client_args][invariant]") {
    for (const auto& args : {std::vector<const char*>{"run", "x", "--server="},
                             std::vector<const char*>{"run", "x", "--server", ""},
                             std::vector<const char*>{"--server="}}) {
        const auto parsed = Parse(args);
        CHECK(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("--server needs a target") != std::string::npos);
    }
    for (const auto& args : {std::vector<const char*>{"run", "x", "--agent="},
                             std::vector<const char*>{"run", "x", "--agent", ""}}) {
        const auto parsed = Parse(args);
        CHECK(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("--agent needs a preset name") != std::string::npos);
    }
}

TEST_CASE("the version and help flags take no value", "[client_args]") {
    for (const char* flag : {"--version=x", "--help=x"}) {
        const auto parsed = Parse({flag});
        CHECK(parsed.action == ParsedArgs::Action::Error);
        CHECK(parsed.error.find("takes no value") != std::string::npos);
    }
}

TEST_CASE("every flag value that becomes a proto3 string is sanitized",
          "[client_args][invariant]") {
    const auto parsed = Parse({"run", "x", "--resume", "caf\xE9", "--agent", "caf\xE9",
                               "--model", "local/caf\xE9", "--signals", "caf\xE9,ok"});
    REQUIRE(parsed.action == ParsedArgs::Action::Headless);
    CHECK(parsed.headless.resume_session_id == "caf\xEF\xBF\xBD");
    CHECK(parsed.headless.agent_preset == "caf\xEF\xBF\xBD");
    CHECK(parsed.headless.model == "local/caf\xEF\xBF\xBD");
    REQUIRE(parsed.headless.signals.size() == 2);
    CHECK(parsed.headless.signals[0] == "caf\xEF\xBF\xBD");
}

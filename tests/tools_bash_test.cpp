#include <catch2/catch_test_macros.hpp>

#include "minimal/tools/arguments.hpp"
#include <catch2/matchers/catch_matchers_string.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/config/hooks_config.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/sidecar/policy.hpp"
#include "minimal/tools/permission_spec.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "background_registry.hpp"
#include "bash_session_state.hpp"
#include "stage_normalize.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"
#include "command_scanner.hpp"
#include "bash_process.hpp"
#include "minimal/sidecar/memory_scope.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "tools-bash/permission.hpp"

using namespace minimal;
using minimal::testing::TempDir;
using tools_bash::BackgroundTaskRegistry;
using tools_bash::BashSessionStateStore;
using tools_bash::BashSettings;
using tools_bash::ScanCommand;

namespace {

std::int64_t ElapsedMs(std::chrono::steady_clock::time_point from) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - from)
        .count();
}

// Polls a predicate with a deadline -- the standard shape for waiting on a
// detached watcher's observable effects without sleeping a fixed time.
template <typename Pred>
bool WaitFor(Pred&& pred, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

struct Fixture {
    TempDir dir;
    BashSessionStateStore store;
    BackgroundTaskRegistry background;
    BashSettings settings;  // defaults: 64 KiB cap, /bin/sh
    // The operator's limits a call gets on its context (settings.json
    // tools.auto_detach_s and tools.max_runtime_s); none unless a test sets one.
    std::chrono::milliseconds auto_detach{0};
    std::chrono::milliseconds max_runtime{0};

    // The deferred-completion fakes, needed by any Run() that selects the
    // background path: without schedule_injection the tool refuses the mode
    // (the result would be silently lost), which is its own tested contract.
    std::shared_ptr<const void> lifetime = std::make_shared<int>(0);

    // What a call's handles write into. Shared with the handles, never
    // borrowed: a detached run's watcher keeps them past the call (they are
    // lifetime-safe, tools/tool.hpp), and a live channel pointing at Run's
    // own Outcome, or an injection into the Fixture, wrote into whatever
    // frame was there once the call or the test had returned.
    template <typename T>
    struct Shared {
        std::mutex mu;
        T value;
    };
    std::shared_ptr<Shared<std::vector<llm::Message>>> injected =
        std::make_shared<Shared<std::vector<llm::Message>>>();
    // Every session a call ran under, for the teardown below.
    std::set<std::string> sessions;

    // A test that ends with a detached task still running (a failure,
    // usually) ends its session: the expired lifetime kills each task within
    // a poll slice, and waiting for that keeps its process group from
    // outliving the test.
    ~Fixture() {
        lifetime.reset();
        // Reported, not thrown: a destructor may run while a failed REQUIRE
        // unwinds. A task that will not die stays harmless -- its handles
        // own what they write into -- but it is a bug worth a failure.
        for (const auto& session : sessions) {
            // Terminal only after the watcher's stop finished: SIGTERM, the
            // grace, SIGKILL and the bounded reap, plus slack for a loaded runner.
            CHECK(WaitFor([&] { return background.CountRunning(session) == 0; },
                          minimal::sidecar::kTerminateGrace +
                              minimal::sidecar::kPostKillReapCeiling + std::chrono::seconds(5)));
        }
    }

    struct Outcome {
        tools::ToolResult result;
        std::string streamed;  // everything emit_output received (the live channel)
        std::int64_t elapsed_ms = 0;
    };

    Outcome Run(const nlohmann::json& input, std::function<bool()> is_cancelled = {},
                const std::string& session_id = "s1") {
        auto tool = tools_bash::MakeBashTool(settings, store, background);
        Outcome out;
        sessions.insert(session_id);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = session_id;
        ctx.project_root = dir.path();
        ctx.is_cancelled = std::move(is_cancelled);
        // This call's live channel; a detached run's watcher keeps writing
        // here after the call returns.
        auto live = std::make_shared<Shared<std::string>>();
        ctx.emit_output = [live](std::string_view chunk) {
            std::lock_guard<std::mutex> lock(live->mu);
            live->value += chunk;
        };
        ctx.tool_use_id = "tu-fixture";
        ctx.schedule_injection = [injected = injected](llm::Message message) {
            std::lock_guard<std::mutex> lock(injected->mu);
            injected->value.push_back(std::move(message));
            return true;
        };
        ctx.session_lifetime = lifetime;
        ctx.auto_detach = auto_detach;
        ctx.max_runtime = max_runtime;
        const auto started = std::chrono::steady_clock::now();
        out.result = tool->execute(input, ctx);
        out.elapsed_ms = ElapsedMs(started);
        std::lock_guard<std::mutex> lock(live->mu);
        out.streamed = live->value;
        return out;
    }

    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const std::string& session_id = "s1") {
        auto tool = tools_bash::MakeBashTool(settings, store, background);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = session_id;
        ctx.project_root = dir.path();
        return tool->Disclose(input, ctx);
    }

    std::filesystem::path Write(const std::string& name, const std::string& content) {
        const auto path = dir.path() / name;
        std::ofstream out(path, std::ios::binary);
        out << content;
        return path;
    }

    std::filesystem::path Cwd(const std::string& session_id = "s1") {
        return store.Snapshot(session_id, dir.path()).cwd;
    }
};

bool Names(const tools_bash::ScanResult& result, const std::string& word) {
    return std::find(result.command_words.begin(), result.command_words.end(), word) !=
           result.command_words.end();
}

bool HasStage(const tools_bash::ScanResult& result, const std::string& stage) {
    return std::find(result.stages.begin(), result.stages.end(), stage) != result.stages.end();
}

bool ReachedTerminal(tools::BackgroundTaskEvent::State state) {
    return state != tools::BackgroundTaskEvent::State::kStarted;
}

bool Offers(const tools::PermissionDisclosure& disclosure, const std::string& suffix) {
    return std::any_of(disclosure.grants.begin(), disclosure.grants.end(),
                       [&suffix](const tools::GrantOffer& offer) {
                           return offer.key.size() >= suffix.size() &&
                                  offer.key.compare(offer.key.size() - suffix.size(),
                                                    suffix.size(), suffix) == 0;
                       });
}

// The bash rules production builds: the plugin's real spec (bash: ask,
// command-line patterns) under an operator slice as plugins.d/tools-bash.json
// would carry it.
tools::PermissionPolicy BashPolicy(const nlohmann::json& operator_slice = nullptr) {
    const auto spec = tools_bash::MakePermissionSpec();
    const auto slice = tools::ParseStandardSlice(spec, operator_slice, "plugins.d/tools-bash.json");
    tools::PermissionPolicy policy;
    policy.tools = tools::ResolveSpec(spec, "tools-bash", &slice, nullptr);
    return policy;
}

}  // namespace

// --- display payload -------------------------------------------------------------

TEST_CASE("bash results carry a process display payload with the run's facts",
          "[tools_bash][display]") {
    Fixture f;
    SECTION("success") {
        const auto out = f.Run({{"command", "echo hi"}});
        const auto& display = out.result.display;
        REQUIRE(display.at("kind") == "process");
        CHECK(display.at("command") == "echo hi");
        CHECK(display.at("exit_code") == 0);
        CHECK(display.at("output") == "hi\n");
        CHECK(display.at("output_truncated") == false);
        CHECK(display.at("cancelled") == false);
        CHECK(display.at("timed_out") == false);
        CHECK(display.at("duration_ms").is_number_integer());
        CHECK_FALSE(display.at("cwd").get<std::string>().empty());
    }
    SECTION("a non-zero exit is a field; the footer stays in the model's text only") {
        const auto out = f.Run({{"command", "echo oops; exit 3"}});
        CHECK(out.result.is_error);
        CHECK(out.result.content_text.find("exit status: 3") != std::string::npos);
        CHECK(out.result.display.at("exit_code") == 3);
        CHECK(out.result.display.at("output") == "oops\n");
    }
    SECTION("a long output keeps only its tail") {
        // No SIGPIPE'd producer (`yes | head` kills yes): exactly 20000 bytes.
        const auto out = f.Run({{"command", "head -c 20000 /dev/zero | tr '\\0' x"}});
        CHECK(out.result.content_text.size() == 20000);   // the model still gets it all
        CHECK(out.result.display.at("output_truncated") == true);
        CHECK(out.result.display.at("output").get<std::string>().size() == 16 * 1024);
    }
}

// --- scanner (pure, no I/O) ------------------------------------------------------
//
// The scanner exists only to name what a prompt should disclose. It never
// rejects: the string reaches /bin/sh either way.

TEST_CASE("scanner names the program of each pipeline stage", "[tools_bash][scanner]") {
    const auto piped = ScanCommand("make 2>&1 | tail -50");
    CHECK(piped.complete);
    CHECK((piped.command_words == std::vector<std::string>{"make", "tail"}));

    const auto chained = ScanCommand("echo x > out.txt && cat out.txt");
    CHECK(chained.complete);
    CHECK((chained.command_words == std::vector<std::string>{"echo", "cat"}));

    // Redirection operands are filenames, never programs.
    CHECK_FALSE(Names(chained, "out.txt"));

    const auto assigned = ScanCommand("FOO=1 BAR=2 make install");
    CHECK(assigned.complete);
    CHECK((assigned.command_words == std::vector<std::string>{"make"}));
}

TEST_CASE("scanner does not split inside quotes", "[tools_bash][scanner]") {
    const auto result = ScanCommand("echo 'a;b|c' | tr a-z A-Z");
    CHECK(result.complete);
    CHECK((result.command_words == std::vector<std::string>{"echo", "tr"}));
}

TEST_CASE("scanner recurses into command substitution", "[tools_bash][scanner]") {
    // The regression this guards: treating $( ) as a blind spot would strand
    // `make -j$(nproc)` -- an entirely ordinary command -- in permanent
    // re-prompting, because it could never satisfy the grant conjunction.
    const auto arith = ScanCommand("make -j$(nproc)");
    CHECK(arith.complete);
    CHECK((arith.command_words == std::vector<std::string>{"make", "nproc"}));

    const auto backtick = ScanCommand("echo `id`");
    CHECK(backtick.complete);
    CHECK((backtick.command_words == std::vector<std::string>{"echo", "id"}));

    // ${...} is parameter expansion, not a command context.
    const auto param = ScanCommand("echo \"${HOME}/x\" | wc -c");
    CHECK(param.complete);
    CHECK((param.command_words == std::vector<std::string>{"echo", "wc"}));
}

TEST_CASE("scanner reports incomplete when the program is not a literal",
          "[tools_bash][scanner]") {
    // Not a list of scary programs -- the criterion is whether anything CAN be
    // named. `$X` and `eval` have no program to resolve or grant.
    CHECK_FALSE(ScanCommand("$X --flag").complete);
    CHECK(ScanCommand("$X --flag").command_words.empty());
    CHECK_FALSE(ScanCommand("eval \"$CMD\"").complete);
    CHECK_FALSE(ScanCommand(". ./script.sh").complete);
    CHECK_FALSE(ScanCommand("").complete);
    CHECK_FALSE(ScanCommand("   ").complete);
}

TEST_CASE("scanner names an interpreter without special-casing it", "[tools_bash][scanner]") {
    // `bash -c '...'` HAS a program: bash. It is named like any other, so a grant
    // on /bin/bash covers it. Refusing to honour that while honouring a grant on
    // git would be an interpreter denylist -- the same theatre as an executable
    // allowlist, and defeated the same way.
    const auto result = ScanCommand("bash -c 'rm -rf /'");
    CHECK(result.complete);
    CHECK((result.command_words == std::vector<std::string>{"bash"}));
}

TEST_CASE("shell keywords do not consume the command slot", "[tools_bash][scanner]") {
    // THE REGRESSION, and it was a live authorisation hole rather than a missed
    // grant. `then` was recorded as the program of its list, which demoted `rm`
    // to an argument -- so `rm` was never disclosed, `complete` stayed true
    // because nothing had failed, and a session already holding a grant on the
    // harmless `ls` satisfied the whole conjunction and ran `rm -rf /` with no
    // prompt at all. See the invariant in command_scanner.hpp.
    const auto branch = ScanCommand("ls; if true; then rm -rf /; fi");
    CHECK(Names(branch, "rm"));
    CHECK_FALSE(Names(branch, "then"));
    CHECK_FALSE(Names(branch, "if"));
    CHECK_FALSE(Names(branch, "fi"));

    // The same slot-stealing shape in every other compound form.
    CHECK(Names(ScanCommand("for f in *.o; do rm $f; done"), "rm"));
    CHECK(Names(ScanCommand("while read -r l; do rm $l; done"), "rm"));
    CHECK(Names(ScanCommand("time rm -rf /"), "rm"));
    CHECK(Names(ScanCommand("! rm -rf /"), "rm"));
    CHECK(Names(ScanCommand("if [ -f x ]; then rm x; else mv y x; fi"), "mv"));

    // A keyword alone names nothing, and nothing nameable means incomplete --
    // it must not resolve to a complete, empty disclosure that grants itself.
    CHECK_FALSE(ScanCommand("fi").complete);
}

TEST_CASE("scanner treats $'...' as the literal word it is", "[tools_bash][scanner]") {
    // `$'` used to be consumed as a two-character `$x` token, leaving the
    // closing quote to open a fresh quote region that swallowed the rest of the
    // line -- so the pipeline stage after it vanished from the disclosure.
    const auto ansi = ScanCommand("grep $'\\t' file | wc -l");
    CHECK(ansi.complete);
    CHECK(Names(ansi, "grep"));
    CHECK(Names(ansi, "wc"));

    // A program spelled with ANSI-C quoting is still a literal program.
    const auto quoted = ScanCommand("$'rm' -rf /");
    CHECK(quoted.complete);
    CHECK((quoted.command_words == std::vector<std::string>{"rm"}));

    CHECK_FALSE(ScanCommand("grep $'unterminated").complete);
}

TEST_CASE("scanner disclosure is a lower bound", "[tools_bash][scanner]") {
    // Documenting the accepted limit rather than pretending it away: semantic
    // indirection is invisible to any parser, so the prompt wording must not
    // imply the list is exhaustive.
    const auto result = ScanCommand("find . -name '*.o' | xargs rm");
    CHECK(result.complete);
    CHECK((result.command_words == std::vector<std::string>{"find", "xargs"}));
    CHECK_FALSE(Names(result, "rm"));  // rm is xargs' argument, not a command word
}

// --- scanner: the grammar ----------------------------------------------------------
//
// The tree-sitter-bash rewrite adds two guarantees the hand-rolled walker
// could not make: input the parser does not understand fails closed, and
// constructs that are data rather than commands are no longer scanned as
// commands. The tests above are the contract this half must keep unchanged.

TEST_CASE("scanner fails closed on input the grammar does not understand",
          "[tools_bash][scanner]") {
    // tree-sitter is error-recovering: it produces a tree for garbage rather
    // than refusing. ERROR and MISSING nodes are the only signal that it
    // guessed, and a guessed parse must not report itself complete -- that is
    // exactly how the reserved-word hole once authorized more than the
    // operator saw.
    CHECK_FALSE(ScanCommand("echo \"unclosed").complete);   // ERROR node
    CHECK_FALSE(ScanCommand("foo $( bar").complete);        // MISSING ')'
    CHECK_FALSE(ScanCommand("rm -rf /; if true; then").complete);  // MISSING fi

    // Failing closed does not mean failing usefully-blind: what DID parse is
    // still named, so a grant on the literal prefix can do its job once the
    // operator has seen the rest.
    CHECK(Names(ScanCommand("foo $( bar"), "foo"));
    CHECK(Names(ScanCommand("rm -rf /; if true; then"), "rm"));
}

TEST_CASE("heredoc bodies are data, not commands", "[tools_bash][scanner]") {
    // The hand-rolled walker scanned heredoc bodies as commands, so this
    // offered a grant for rm -- a program that only ever existed as an
    // echoed line of text.
    const auto result = ScanCommand("cat <<'EOF'\nrm -rf /\nEOF");
    CHECK(result.complete);
    CHECK((result.command_words == std::vector<std::string>{"cat"}));
    CHECK_FALSE(Names(result, "rm"));
}

TEST_CASE("scanner names command positions the grammar structures",
          "[tools_bash][scanner]") {
    // Function bodies, subshells, case arms: the grammar yields command_name
    // nodes at each, where the walker approximated or over-recorded.
    CHECK(Names(ScanCommand("f() { rm -rf /; }"), "rm"));
    CHECK(Names(ScanCommand("(cd /tmp && ls)"), "cd"));
    CHECK(Names(ScanCommand("(cd /tmp && ls)"), "ls"));
    CHECK(Names(ScanCommand("case $x in a) rm -rf /;; esac"), "rm"));

    // `coproc` is one of the two keywords the grammar leaves UNstructured --
    // it parses as a plain command with `{ rm -rf /; }` smeared into its
    // arguments -- so the reserved-word rule must recover the real program
    // from among them.
    CHECK(Names(ScanCommand("coproc thing { rm -rf /; }"), "rm"));

    // Conversely, positions that are NOT commands are no longer recorded as
    // programs. The old walker named the loop variable `f` (and `[`), each of
    // which could only ever contribute a junk grant offer.
    CHECK_FALSE(Names(ScanCommand("for f in *.o; do rm $f; done"), "f"));
    CHECK_FALSE(Names(ScanCommand("if [ -f x ]; then rm x; fi"), "["));
}

TEST_CASE("a computed program is incomplete even mid-word", "[tools_bash][scanner]") {
    // `foo$(nproc) bar`: the program is built by substitution, so there is no
    // literal to name. The old walker saw a word that merely BEGAN with a
    // literal and confidently recorded `foo` -- over-confident in exactly the
    // way `complete` exists to prevent. The substitution's own command is
    // still a literal and still named.
    const auto computed = ScanCommand("foo$(nproc) bar");
    CHECK_FALSE(computed.complete);
    CHECK(Names(computed, "nproc"));
    CHECK_FALSE(Names(computed, "foo"));

    CHECK_FALSE(ScanCommand("v$i").complete);
}

TEST_CASE("quoted programs are named unquoted", "[tools_bash][scanner]") {
    // The disclosure feeds PATH resolution, so the program a quoted spelling
    // invokes -- not its quote characters -- is what must be named.
    CHECK((ScanCommand("'ls' -la").command_words == std::vector<std::string>{"ls"}));
    CHECK((ScanCommand("\"echo\" hi").command_words == std::vector<std::string>{"echo"}));
    CHECK((ScanCommand("$'rm' -rf /").command_words == std::vector<std::string>{"rm"}));
}

// --- settings ----------------------------------------------------------------------

TEST_CASE("scanner stages: one per command node, whole stage text", "[tools_bash][scanner][stages]") {
    const auto result = ScanCommand("git status | wc -l | head -5");
    CHECK(result.complete);
    REQUIRE(result.stages.size() == 3);
    CHECK(HasStage(result, "git status"));
    CHECK(HasStage(result, "wc -l"));
    CHECK(HasStage(result, "head -5"));
}

TEST_CASE("scanner stages: an env prefix stays in the stage, and is dropped for ask/deny",
          "[tools_bash][scanner][stages]") {
    // `GIT_EXTERNAL_DIFF=x git diff` makes git run x: an allow on `git diff *`
    // must not vouch for it, so the prefix is part of what allow rules see.
    const auto result = ScanCommand("MINIMAL_CONFIG_DIR=/tmp/x ./server --listen s");
    REQUIRE(result.stages.size() == 1);
    CHECK(HasStage(result, "MINIMAL_CONFIG_DIR=/tmp/x ./server --listen s"));
    // Without it, for deny rules anchored at the program word.
    CHECK((result.unprefixed_stages == std::vector<std::string>{"./server --listen s"}));
    CHECK(ScanCommand("git diff").unprefixed_stages.empty());
    const auto two = ScanCommand("A=1 B='x y' make all");
    CHECK(HasStage(two, "A=1 B='x y' make all"));
    CHECK((two.unprefixed_stages == std::vector<std::string>{"make all"}));
    // A quoted reserved-word spelling stays in the stage.
    const auto quoted = ScanCommand("'time' make all");
    CHECK(HasStage(quoted, "'time' make all"));
    // `time`/`coproc` in the command slot are demoted, as for command_words.
    const auto timed = ScanCommand("time make all");
    REQUIRE(timed.stages.size() == 1);
    CHECK(HasStage(timed, "make all"));
    // After a demoted keyword, NAME=value words are still the env prefix.
    const auto timed_prefix = ScanCommand("time FOO=1 BAR=x sudo make install");
    CHECK(HasStage(timed_prefix, "FOO=1 BAR=x sudo make install"));
    CHECK((timed_prefix.unprefixed_stages == std::vector<std::string>{"sudo make install"}));
    // Not an assignment: an argument (`time ./x=1`), or after the program.
    CHECK(ScanCommand("time ./x=1 go").unprefixed_stages.empty());
    CHECK(ScanCommand("time make X=1").unprefixed_stages.empty());
}

TEST_CASE("scanner stages: substitutions and bodies contribute their stages too",
          "[tools_bash][scanner][stages]") {
    // The conjunction must cover every program the parse names, wherever it
    // sits -- the same rule the grant conjunction follows.
    const auto subst = ScanCommand("make -j$(nproc) all");
    CHECK(HasStage(subst, "make -j$(nproc) all"));
    CHECK(HasStage(subst, "nproc"));
    const auto assign = ScanCommand("X=$(rm -rf /) ls");
    CHECK(HasStage(assign, "X=$(rm -rf /) ls"));
    CHECK(HasStage(assign, "rm -rf /"));
}

TEST_CASE("scanner stages: a statement that sets shell variables is a stage",
          "[tools_bash][scanner][stages]") {
    // An exported value reaches every later program, in this call and --
    // through the persisted env -- in later ones: the allow conjunction must
    // cover it like a command.
    for (const auto& [command, stage] : std::vector<std::pair<std::string, std::string>>{
             {"export GIT_EXTERNAL_DIFF=x; git diff", "export GIT_EXTERNAL_DIFF=x"},
             {"GIT_EXTERNAL_DIFF=x; git diff", "GIT_EXTERNAL_DIFF=x"},
             {"A=1 B=2; git diff", "A=1 B=2"},
             {"readonly R=1; git diff", "readonly R=1"},
             {"unset GIT_DIR; git diff", "unset GIT_DIR"},
         }) {
        CAPTURE(command);
        const auto scan = ScanCommand(command);
        CHECK(scan.complete);
        CHECK(HasStage(scan, stage));
        CHECK(HasStage(scan, "git diff"));
        CHECK(scan.stages.size() == 2);
    }
    // A command's own prefix is that command's stage, not one of its own.
    CHECK(ScanCommand("A=1 B=2 make").stages.size() == 1);
    CHECK(ScanCommand("export A=1 B=2").stages.size() == 1);
    // The counter of an arithmetic for is not a statement; its body's are.
    const auto counted = ScanCommand("for ((i=0; i<3; i++)); do echo $i; done");
    CHECK(counted.complete);
    CHECK((counted.stages == std::vector<std::string>{"echo $i"}));
    CHECK(HasStage(ScanCommand("for ((i=0; i<3; i++)); do X=1; done"), "X=1"));
}

TEST_CASE("scanner stages: redirects are cut out of the stage, wherever they sit",
          "[tools_bash][scanner][stages]") {
    // A rule names a program and its words. A redirect in front of the
    // program used to lead the stage (`> /dev/null rm -rf /`), so no rule
    // anchored at the program word matched it.
    for (const auto& [command, stage] : std::vector<std::pair<std::string, std::string>>{
             {"> /dev/null rm -rf /", "rm -rf /"},
             {"2>&1 sudo rm -rf /", "sudo rm -rf /"},
             {"sh <<< 'echo hi'", "sh"},
             {"rm -rf / <<< x", "rm -rf /"},
             {"rm -rf / 2>&1", "rm -rf /"},
             {"git  diff   HEAD", "git  diff   HEAD"},  // the words as written
             {"FOO=1 > x time make all", "FOO=1 make all"},
         }) {
        CAPTURE(command);
        const auto scan = ScanCommand(command);
        CHECK((scan.stages == std::vector<std::string>{stage}));
    }
    // The grammar runs a redirect's destination on over the words after it;
    // the shell takes one, and the rest are the command's arguments.
    CHECK(HasStage(ScanCommand("rm > /dev/null -rf /"), "rm -rf /"));
    CHECK(HasStage(ScanCommand("rm -f > /dev/null -r /"), "rm -f -r /"));
    CHECK(HasStage(ScanCommand("ls | rm 2>/dev/null -rf /"), "rm -rf /"));
    CHECK(HasStage(ScanCommand("ls && rm > /dev/null -rf /"), "rm -rf /"));
    CHECK(HasStage(ScanCommand("ls >&- foo"), "ls foo"));
    const auto written = ScanCommand("echo x > out.txt extra");
    CHECK(HasStage(written, "echo x extra"));
    CHECK((written.write_targets == std::vector<std::string>{"out.txt"}));
    // So does a heredoc's start, and a negated command's redirect.
    CHECK(HasStage(ScanCommand("head <<EOF -n 5\nx\nEOF"), "head -n 5"));
    CHECK(HasStage(ScanCommand("cat <<'EOF' extra\nx\nEOF"), "cat extra"));
    const auto negated = ScanCommand("! ls > /dev/null -la");
    CHECK(negated.complete);
    CHECK(HasStage(negated, "ls -la"));
    // After a compound statement the shell refuses such words: not understood.
    CHECK_FALSE(ScanCommand("{ ls; } > /dev/null -rf /").complete);
}

TEST_CASE("allow eligibility: file redirects disqualify, inert ones do not",
          "[tools_bash][scanner][stages]") {
    CHECK_FALSE(ScanCommand("git diff > /tmp/x.txt").allow_eligible);
    CHECK_FALSE(ScanCommand("make >> build.log").allow_eligible);
    CHECK_FALSE(ScanCommand("make &> build.log").allow_eligible);
    CHECK_FALSE(ScanCommand("make 2> err.log").allow_eligible);
    CHECK_FALSE(ScanCommand("git diff 2>/tmp/err.log").allow_eligible);
    CHECK_FALSE(ScanCommand("echo hi > out.txt && ls").allow_eligible);
    CHECK_FALSE(ScanCommand("tee >(gzip > f.gz) < in").allow_eligible);
    // An input redirect from a file is a read, judged by bash_read on its
    // own: the stages stay eligible.
    CHECK(ScanCommand("git diff < in.txt").allow_eligible);
    CHECK(ScanCommand("make < input.txt").allow_eligible);
    const auto body = ScanCommand("while read l; do echo $l; done < input.txt");
    CHECK(body.allow_eligible);
    CHECK((body.read_targets == std::vector<std::string>{"input.txt"}));
    CHECK(HasStage(body, "read l"));
    CHECK(HasStage(body, "echo $l"));
    // Inert redirects: still eligible.
    CHECK(ScanCommand("cat foo 2>/dev/null").allow_eligible);
    CHECK(ScanCommand("make 2>&1 | head").allow_eligible);
    CHECK(ScanCommand("cat f 2>&-").allow_eligible);
    CHECK(ScanCommand("make all | tee build.log > /dev/null").allow_eligible);
    CHECK(ScanCommand("make < /dev/null").allow_eligible);
}

TEST_CASE("allow eligibility: >& writes a file unless the destination is pure digits",
          "[tools_bash][scanner][stages]") {
    // Regression: `>&` used to be treated as an inert fd-dup unconditionally,
    // so `cmd >& file` (bash reads a non-digit destination after `>&` exactly
    // like `&>`) silently disqualified nothing -- an allow rule on the
    // command let it overwrite a file with no prompt.
    CHECK_FALSE(ScanCommand("git status >& /tmp/out").allow_eligible);
    CHECK_FALSE(ScanCommand("echo x >& out").allow_eligible);
    CHECK_FALSE(ScanCommand("echo x >&out").allow_eligible);
    // A pure-digit (or `-`) destination after `>&` really is a duplication,
    // not a filename, and must stay eligible.
    CHECK(ScanCommand("make 2>&1 | head").allow_eligible);
    CHECK(ScanCommand("echo x >&2").allow_eligible);
    CHECK(ScanCommand("cat f 2>&-").allow_eligible);
    // >& to /dev/null writes nothing anyone wants a rule about.
    CHECK(ScanCommand("make >& /dev/null").allow_eligible);
}

TEST_CASE("scanner reports incomplete when time/coproc's program is not a literal",
          "[tools_bash][scanner]") {
    // Regression: `time`/`coproc` demote their next word to arguments
    // unconditionally, even when that word is not itself a literal -- so
    // `time $X foo` recorded {foo} and reported complete=true, satisfying a
    // grant conjunction that never named the actual program ($X).
    const auto computed = ScanCommand("time $X foo");
    CHECK_FALSE(computed.complete);
    const auto piped = ScanCommand("ls && time $SHELL -c 'rm -rf x'");
    CHECK_FALSE(piped.complete);
    // A literal program after time/coproc is unaffected.
    CHECK(ScanCommand("time rm -rf /").complete);
    CHECK(Names(ScanCommand("time rm -rf /"), "rm"));
}

TEST_CASE("scanner does not let command/builtin hide their real program",
          "[tools_bash][scanner]") {
    // Regression: `command`/`builtin` are ordinary literal command_names to
    // the grammar (unlike time/coproc, which the grammar leaves unstructured),
    // so `command rm -rf x` recorded {command} and never named rm -- a grant
    // on an unrelated command like `ls` then satisfied the conjunction for a
    // line that actually ran rm.
    const auto result = ScanCommand("ls && command rm -rf x");
    CHECK(result.complete);
    CHECK(Names(result, "rm"));
    CHECK_FALSE(Names(result, "command"));
    const auto builtin = ScanCommand("builtin cd /tmp");
    CHECK(builtin.complete);
    CHECK(Names(builtin, "cd"));
    // An option flag (-p/-v/-V) right after the wrapper is not parsed, so the
    // scanner fails closed rather than naming the flag as the program.
    CHECK_FALSE(ScanCommand("command -p rm -rf x").complete);
}

TEST_CASE("a wrapped program slot holding a flag or unnamed code fails closed",
          "[tools_bash][scanner]") {
    // Regression: only the wrapper itself was checked, so `time eval ...`
    // recorded eval as an ordinary program and `time -p $X` named the flag,
    // both complete -- a held grant on ls then covered the line.
    for (const char* line : {"ls && time eval \"$CMD\"", "time -p $X", "coproc exec ls",
                             "builtin eval x", "time command eval x", "time . ./script"}) {
        CAPTURE(line);
        CHECK_FALSE(ScanCommand(line).complete);
    }
    CHECK(Names(ScanCommand("time eval x"), "eval"));
    CHECK_FALSE(ScanCommand("command eval 'rm -rf /'").complete);
    // trap runs its string at the signal, in this same call.
    CHECK_FALSE(ScanCommand("trap 'rm -rf /' EXIT").complete);
    // env -S runs its value as a command line.
    for (const char* line : {"env -S 'rm -rf /'", "env --split-string='rm -rf /'",
                             "env -iS 'rm x'"}) {
        CAPTURE(line);
        CHECK_FALSE(ScanCommand(line).complete);
    }
    CHECK(ScanCommand("env FOO=1 ls").complete);
    // Behind a wrapper too, and however -S is quoted.
    for (const char* line : {"time env -S 'rm -rf /'", "command env -S 'rm x'",
                             "env $'-S' 'rm -rf /'"}) {
        CAPTURE(line);
        CHECK_FALSE(ScanCommand(line).complete);
    }
    // time's one option is -p: any other flag there fails closed.
    CHECK_FALSE(ScanCommand("time -x rm y").complete);
    // time's own option and an env prefix leave the program in the slot:
    // the stage starts with it.
    const auto timed = ScanCommand("time -p rm -rf /");
    CHECK(timed.complete);
    CHECK(Names(timed, "rm"));
    CHECK(std::find(timed.stages.begin(), timed.stages.end(), "rm -rf /") != timed.stages.end());
    const auto prefixed = ScanCommand("time FOO=1 make");
    CHECK(prefixed.complete);
    CHECK(Names(prefixed, "make"));
    // A wrapper wrapping a literal program still names it.
    const auto nested = ScanCommand("time command git status");
    CHECK(nested.complete);
    CHECK(Names(nested, "git"));
}

TEST_CASE("bare braces never make a fabricated literal", "[tools_bash][scanner]") {
    // Held as it stands (a review read the grammar as dropping the brace
    // tokens and joining the named parts into `a.env` or `rm-rfx`).
    CHECK_FALSE(ScanCommand("ls && {rm,-rf,x}").complete);
    const auto braced = ScanCommand("cat {a,.env}");
    CHECK_FALSE(braced.read_targets_known);
    CHECK(std::find(braced.read_targets.begin(), braced.read_targets.end(), "a.env") ==
          braced.read_targets.end());
    // A brace pair the shell keeps as written is still that literal.
    const auto exec = ScanCommand("cat {}");
    CHECK(std::find(exec.read_targets.begin(), exec.read_targets.end(), "{}") !=
          exec.read_targets.end());
}

TEST_CASE("a quoted reserved word is the program it spells", "[tools_bash][scanner]") {
    // Regression: the dequoted 'time' was taken for the reserved word, so
    // the next word stood in as the program -- while the shell, which only
    // honours the keyword unquoted, ran the time BINARY: `-o f` made it
    // write f under a disclosure that named git and reported complete.
    for (const char* quoted : {"'time' -o f git status", "\"time\" -o f git status",
                               "ti'me' -o f git status"}) {
        CAPTURE(quoted);
        const auto scan = ScanCommand(quoted);
        CHECK(Names(scan, "time"));
        CHECK(scan.command_words.front() == "time");
    }
    // Unquoted it is still the keyword, and git the program.
    const auto keyword = ScanCommand("time git status");
    CHECK(keyword.complete);
    CHECK_FALSE(Names(keyword, "time"));
    CHECK(Names(keyword, "git"));
    // command/builtin are builtins either way: still unwrapped.
    CHECK(Names(ScanCommand("'command' rm -rf x"), "rm"));
}

TEST_CASE("a backslash in a double-quoted program fails closed", "[tools_bash][scanner]") {
    // Regression: "r\<newline>m" runs rm -- backslash-newline is a line
    // continuation inside double quotes -- but the scan recorded the text as
    // written, a name nothing resolves, so Disclose dropped it and a grant on
    // ls covered the line.
    CHECK_FALSE(ScanCommand("ls && \"r\\\nm\" -rf x").complete);
    CHECK_FALSE(ScanCommand("\"\\rm\" -rf x").complete);
    CHECK_FALSE(ScanCommand("x\"r\\\nm\" -rf x").complete);
    // A plain double-quoted program is unaffected.
    const auto plain = ScanCommand("\"rm\" -rf x");
    CHECK(plain.complete);
    CHECK((plain.command_words == std::vector<std::string>{"rm"}));
}

TEST_CASE("scanner rejects escaped/expanded literals as unnamed programs",
          "[tools_bash][scanner]") {
    // Regression: a backslash-escaped, tilde-led, or glob/brace-bearing word
    // in command position recorded its RAW spelling as the program (`\rm`,
    // `~/bin/deploy`, `/usr/bin/r?`) -- a string nothing on disk answers to --
    // while reporting complete=true, so a grant on an unrelated command (ls)
    // satisfied the conjunction for a line that actually ran rm.
    CHECK_FALSE(ScanCommand("ls && \\rm -rf x").complete);
    CHECK_FALSE(ScanCommand("r\\m -rf x").complete);
    CHECK_FALSE(ScanCommand("~/bin/deploy").complete);
    CHECK_FALSE(ScanCommand("/usr/bin/r? -rf x").complete);
    CHECK_FALSE(ScanCommand("/bin/{rm,ls}").complete);
    // An ANSI-C string with an undecoded escape sequence is the same hazard:
    // the driver would run `rm`, but the recorded text is the raw `\x72m`.
    CHECK_FALSE(ScanCommand("$'\\x72m' -rf x").complete);
    // Plain literals, including ANSI-C ones with no escape, are unaffected.
    CHECK((ScanCommand("$'rm' -rf /").command_words == std::vector<std::string>{"rm"}));
    CHECK(ScanCommand("ls -la").complete);
}

TEST_CASE("before_command hook sees every resolved program, not just the first",
          "[tools_bash][hooks]") {
    // Regression: the hook payload carried only the FIRST resolved program
    // and stopped, so a guard hook filtering on a LATER program in the line
    // (program=<rm's path>) never matched "echo start && rm -rf x" -- echo
    // resolves first.
    if (!std::filesystem::exists("/bin/echo") || !std::filesystem::exists("/bin/rm")) return;
    const auto rm_path = std::filesystem::canonical("/bin/rm").string();

    hooks::HookDispatcher dispatcher(common::DefaultLogger());
    const auto point = dispatcher.RegisterPoint(
        {tools_bash::kBeforeCommandPoint, /*veto_capable=*/true, {"program"}});
    config::HookActionConfig action;
    action.on = tools_bash::kBeforeCommandPoint;
    action.command = "exit 2";  // unconditional block when the filter matches
    action.filter = {{"program", rm_path}};
    action.timeout_ms = 2000;
    config::HooksConfig hooks_config;
    hooks_config.default_timeout_ms = 2000;
    hooks_config.hooks.push_back(action);
    (void)dispatcher.Configure(hooks_config);

    Fixture f;
    auto tool = tools_bash::MakeBashTool(f.settings, f.store, f.background, point);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "hook-s1";
    ctx.project_root = f.dir.path();
    ctx.tool_use_id = "tu-hook";

    const auto blocked = tool->execute(
        {{"command", "/bin/echo start && " + rm_path + " -rf /tmp/definitely-not-here"}}, ctx);
    CHECK(blocked.is_error);
    CHECK(blocked.content_text.find("blocked by hook") != std::string::npos);

    // A command that never resolves rm at all is unaffected.
    const auto passed = tool->execute({{"command", "/bin/echo only"}}, ctx);
    CHECK_FALSE(passed.is_error);
}

TEST_CASE("allow eligibility follows completeness", "[tools_bash][scanner][stages]") {
    CHECK_FALSE(ScanCommand("eval \"$CMD\"").allow_eligible);
    CHECK_FALSE(ScanCommand("$X args").allow_eligible);
    CHECK_FALSE(ScanCommand("").allow_eligible);
}

TEST_CASE("staged pattern allow runs a pipeline unprompted through the real gate",
          "[tools_bash][disclosure][stages][integration]") {
    // The end-to-end seam: real BashTool stages x real executor fold. The
    // allow rules cover every stage of `ls | wc -l`, so it must run without a
    // prompt; `ls | sort | wc -l` names an uncovered program and must ask.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));

    testing::GrantingPermissionChecker checker;
    const auto policy = BashPolicy(
        {{"allow", {"ls", "wc -l", "sort"}}, {"deny", nlohmann::json::array({"rm *"})}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();

    const auto piped = executor.Run("t1", "bash", {{"command", "ls | wc -l"}}, ctx);
    CHECK_FALSE(piped.is_error);
    CHECK(checker.seen.empty());  // every stage allow-covered: no prompt

    // A stage with no allow rule: prompted. (A filter on the pipe, `| head
    // -3`, would need none.)
    const auto uncovered = executor.Run("t2", "bash", {{"command", "ls | tr a b"}}, ctx);
    CHECK_FALSE(uncovered.is_error);
    CHECK(checker.seen.size() == 1);

    // A deny rule matches a stage: denied outright, never a prompt.
    const auto denied = executor.Run("t3", "bash", {{"command", "ls | rm -rf /"}}, ctx);
    CHECK(denied.is_error);
    CHECK(checker.seen.size() == 1);
}

TEST_CASE("an allow pattern does not vouch for a stage with an env prefix",
          "[tools_bash][stages][integration]") {
    // `GIT_EXTERNAL_DIFF=x git diff HEAD~1` runs x. It used to stage as
    // `git diff HEAD~1` and ride `git diff *`; now it takes the rule's
    // default unless an allow pattern spells the assignment.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::AlwaysAllowPermissionChecker checker;
    const auto policy = BashPolicy({{"default", "deny"},
                                    {"allow", {"git diff", "git diff *", "GIT_PAGER=cat git log *"}},
                                    {"deny", nlohmann::json::array({"sudo *"})}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    auto verdict = [&](const std::string& command) {
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    using tools::PermissionMode;
    CHECK(verdict("git diff HEAD~1") == PermissionMode::AlwaysAllow);
    for (const char* command :
         {"GIT_EXTERNAL_DIFF=touch git diff HEAD~1", "env GIT_EXTERNAL_DIFF=touch git diff",
          "export GIT_EXTERNAL_DIFF=touch; git diff", "GIT_EXTERNAL_DIFF=touch; git diff",
          "export GIT_EXTERNAL_DIFF=touch && git diff HEAD~1", "GIT_PAGER=less git log -1"}) {
        INFO(command);
        CHECK(verdict(command) == PermissionMode::AlwaysDeny);
    }
    // An allow that names the assignment is the operator's to write.
    CHECK(verdict("GIT_PAGER=cat git log -1") == PermissionMode::AlwaysAllow);
    // The deny side still sees the program word behind the prefix.
    const auto trusting = BashPolicy({{"default", "allow"}, {"deny", {"sudo *"}}});
    tools::ToolExecutor open(registry, checker, trusting, {}, tools::PermissionRunMode::Normal);
    CHECK(open.Explain(std::string("bash"), {{"command", "FOO=1 sudo make install"}}, ctx)->mode ==
          PermissionMode::AlwaysDeny);
    CHECK(open.Explain(std::string("bash"), {{"command", "FOO=1 make"}}, ctx)->mode ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("the scanner records each file a redirect writes", "[tools_bash][scanner][redirect]") {
    using Targets = std::vector<std::string>;
    const auto jq = ScanCommand("jq -r '.[] | .name' in.json > out/names.txt");
    CHECK(jq.writes_files);
    CHECK(jq.write_targets_known);
    CHECK((jq.write_targets == Targets{"out/names.txt"}));
    CHECK(jq.stages.size() == 1);  // the quoted | is jq's, not a pipe
    CHECK_FALSE(jq.allow_eligible);  // the stages alone never vouch for a write

    const auto two = ScanCommand("echo a >> \"my file.txt\" && echo b &> 'log.txt'");
    CHECK((two.write_targets == Targets{"my file.txt", "log.txt"}));
    CHECK(two.write_targets_known);

    // Nothing is written: no targets, nothing to judge.
    for (const char* inert : {"make 2>&1 | tail -5", "echo x > /dev/null", "ls 2>&-", "ls >&- foo",
                              "wc -l < in.txt"}) {
        CAPTURE(inert);
        CHECK_FALSE(ScanCommand(inert).writes_files);
    }

    // A cd is not followed: the target is judged where the command starts.
    CHECK(ScanCommand("cd sub && echo x > f").write_targets_known);
    CHECK(ScanCommand("cd $D && echo x > f").write_targets_known);
    // A target the shell computes: unknown, fail closed.
    for (const char* unknown : {"echo x > $OUT", "echo x > ~/f", "echo x > *.log",
                                "echo x > \"$DIR/f\"", "echo x > a\\ b"}) {
        CAPTURE(unknown);
        const auto scan = ScanCommand(unknown);
        CHECK(scan.writes_files);
        CHECK_FALSE(scan.write_targets_known);
    }
}

TEST_CASE("an incomplete scan knows no write target", "[tools_bash][scanner][redirect]") {
    // Regression: only a literal cd/pushd/popd word cleared
    // write_targets_known, so `\cd /tmp && echo x > f` -- \cd is not a
    // plain word, the scan is incomplete and names no cd -- resolved f in
    // the project, and the write rule judged a path the shell never opened.
    for (const char* hidden : {"\\cd /tmp && echo x > f", "$CD /tmp && echo x > f"}) {
        CAPTURE(hidden);
        const auto scan = ScanCommand(hidden);
        REQUIRE_FALSE(scan.complete);
        CHECK(scan.writes_files);
        CHECK_FALSE(scan.write_targets_known);
    }
    // With no write seen, an incomplete parse still knows no target: what it
    // could not read may be one.
    CHECK_FALSE(ScanCommand("$RUN x").write_targets_known);
    CHECK(ScanCommand("ls").write_targets_known);
}

TEST_CASE("a redirect operator the scan does not know is a write",
          "[tools_bash][scanner][redirect]") {
    // Regression: `1<>file` opens the file for writing, but only the listed
    // output operators counted as writes and only `<`/`<&` as reads, so it
    // was neither -- a write nothing judged.
    // A word glued to an fd-close (`>&-file`) is a file zsh opens for
    // writing (`>& -file`), though bash takes it as an argument.
    for (const char* rw : {"echo x 1<>file", "echo x <>file", "ls && cat 3<> f",
                           "echo x >&-file", "exec >&-out", "echo x 2>&-log"}) {
        CAPTURE(rw);
        const auto scan = ScanCommand(rw);
        CHECK(scan.writes_files);
        CHECK_FALSE(scan.write_targets_known);
        CHECK_FALSE(scan.allow_eligible);
    }
}

TEST_CASE("an input redirect from a file is a read bash_read judges",
          "[tools_bash][scanner][redirect]") {
    // `head < .env` stages as a bare `head`: the shell reads the file, and
    // an allow on `head` never vouched for which one -- the file is judged
    // on its own, as the read tool would judge it.
    using Targets = std::vector<std::string>;
    CHECK((ScanCommand("head < .env").read_targets == Targets{".env"}));
    CHECK((ScanCommand("head<.env").read_targets == Targets{".env"}));
    CHECK((ScanCommand("tail -n 5 < f").read_targets == Targets{"f"}));
    for (const char* unknown : {"wc -c < $F", "git log | tail < ~/x", "cat <&fd"}) {
        CAPTURE(unknown);
        CHECK_FALSE(ScanCommand(unknown).read_targets_known);
    }
    CHECK((ScanCommand("head < .env").stages == std::vector<std::string>{"head"}));
    // Nothing is read from a file.
    for (const char* inert : {"head < /dev/null", "head <&0", "head <&-", "head <<< x",
                              "head <<EOF\nx\nEOF"}) {
        CAPTURE(inert);
        const auto scan = ScanCommand(inert);
        CHECK(scan.read_targets.empty());
        CHECK(scan.read_targets_known);
        CHECK(scan.allow_eligible);
    }

    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    const auto policy = BashPolicy({{"default", "deny"},
                                    {"allow", nlohmann::json::array({"head", "jq *"})},
                                    {"bash_redirect", {{"allow", {"**/out/**"}}}}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    const auto verdict = [&](const std::string& command) {
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    using tools::PermissionMode;
    CHECK(verdict("head") == PermissionMode::AlwaysAllow);
    CHECK(verdict("head < /dev/null") == PermissionMode::AlwaysAllow);
    CHECK(verdict("head < .env") == PermissionMode::AlwaysDeny);
    CHECK(verdict("head < in.txt") == PermissionMode::AlwaysAllow);
    // Outside the project: out_of_workdir, ask. Where the scan cannot say:
    // refused only where out_of_workdir denies.
    CHECK(verdict("head < /etc/hosts") == PermissionMode::Ask);
    CHECK(verdict("head < $F") == PermissionMode::AlwaysAllow);
    CHECK(verdict("jq . > out/x.json") == PermissionMode::AlwaysAllow);
    CHECK(verdict("jq . < in.json > out/x.json") == PermissionMode::AlwaysAllow);
}

TEST_CASE("a redirect is judged as a write by bash_redirect through the real gate",
          "[tools_bash][redirect][integration]") {
    // The use case: parse JSON, save the extract -- with no bypass. The
    // stages pass `bash`, the target passes `bash_redirect`, both or nothing.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::AlwaysAllowPermissionChecker checker;
    const auto policy = BashPolicy({{"default", "deny"},
                                    {"allow", nlohmann::json::array({"jq *"})},
                                    {"bash_redirect", {{"allow", {"**/out/**"}}}}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    auto verdict = [&](const std::string& command) {
        return *executor.Explain(std::string("bash"), {{"command", command}}, ctx);
    };
    using tools::PermissionMode;

    CHECK(verdict("jq -r '.[] | .name' in.json > out/names.txt").mode ==
          PermissionMode::AlwaysAllow);
    CHECK(verdict("jq . in.json >> out/all.json").mode == PermissionMode::AlwaysAllow);
    // A target no pattern allows gets bash's own answer: deny here.
    const auto elsewhere = verdict("jq . in.json > notes.txt");
    CHECK(elsewhere.mode == PermissionMode::AlwaysDeny);
    CHECK(elsewhere.reason.find("notes.txt") != std::string::npos);
    // The stage still has to pass bash.
    CHECK(verdict("sort in.json > out/x").mode == PermissionMode::AlwaysDeny);
    // The dotenv rule holds for redirects as for the write tool.
    CHECK(verdict("jq . in.json > out/.env").mode == PermissionMode::AlwaysDeny);
    // Outside the project folds out_of_workdir in: the stricter of it (ask)
    // and bash's mode (deny here).
    CHECK(verdict("jq . in.json > /tmp/out/x.json").mode == PermissionMode::AlwaysDeny);
    // Unknown targets: no allow acts on the command at all.
    CHECK(verdict("jq . in.json > $OUT").mode == PermissionMode::AlwaysDeny);
    CHECK(verdict("cd out && jq . ../in.json > x.json").mode == PermissionMode::AlwaysDeny);
}

TEST_CASE("a redirect that is not allowed outright is never covered by a grant",
          "[tools_bash][redirect][integration]") {
    // A grant on a program vouches for running it, not for where its output
    // lands: `cat x > ~/.bashrc` used to ride a grant on cat.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::AlwaysAllowPermissionChecker checker;
    const auto policy = BashPolicy();
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();

    const auto plain = *executor.Explain(std::string("bash"), {{"command", "echo hi"}}, ctx);
    CHECK(plain.mode == tools::PermissionMode::Ask);
    CHECK(plain.ask_grantable);
    const auto written =
        *executor.Explain(std::string("bash"), {{"command", "echo hi > out.txt"}}, ctx);
    CHECK(written.mode == tools::PermissionMode::Ask);
    CHECK_FALSE(written.ask_grantable);
}

TEST_CASE("a prompt offers a grant only when the grant could answer it",
          "[tools_bash][grants][integration]") {
    // `ls /` asks because of WHERE it reads, which the outside rule judges
    // by path: a grant on /bin/ls never covers that ask, so offering one
    // minted a standing grant and left the prompt asking again next time.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::AlwaysAllowPermissionChecker checker;
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();

    // bash asks, and the read stays inside: the grant is what answers it.
    tools::ToolExecutor asks(registry, checker, BashPolicy(), {},
                             tools::PermissionRunMode::Normal);
    CHECK_FALSE(asks.Run("t1", "bash", {{"command", "ls"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
    CHECK_FALSE(checker.seen[0].disclosure.grants.empty());

    // bash runs freely; the outside read alone asks: nothing to offer.
    tools::ToolExecutor trusting(registry, checker, BashPolicy({{"default", "allow"}}), {},
                                 tools::PermissionRunMode::Normal);
    CHECK_FALSE(trusting.Run("t2", "bash", {{"command", "ls /"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 2);
    CHECK(checker.seen[1].reason.find("outside the project") != std::string::npos);
    CHECK(checker.seen[1].disclosure.grants.empty());
    // Both ask, the outside read among them: no grant covers it either.
    CHECK_FALSE(asks.Run("t3", "bash", {{"command", "ls /"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 3);
    CHECK(checker.seen[2].disclosure.grants.empty());
    // The same holds for a write the command makes.
    CHECK_FALSE(asks.Run("t4", "bash", {{"command", "echo hi > out.txt"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 4);
    CHECK(checker.seen[3].disclosure.grants.empty());
}

TEST_CASE("a redirect target the shell computes is judged as a write outside the project",
          "[tools_bash][redirect][integration]") {
    // `> ~/.bashrc` names no path the scan can resolve, so it could be
    // anywhere: `bash: allow` must not wave it through where `write` to the
    // same file would ask.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::AlwaysAllowPermissionChecker checker;
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    using tools::PermissionMode;

    const auto open = BashPolicy({{"default", "allow"}});
    tools::ToolExecutor executor(registry, checker, open, {}, tools::PermissionRunMode::Normal);
    const auto verdict = [&](const std::string& command) {
        return *executor.Explain(std::string("bash"), {{"command", command}}, ctx);
    };
    for (const char* unresolved : {"echo x > ~/.bashrc", "echo x > $OUT", "make > *.log"}) {
        INFO(unresolved);
        const auto answer = verdict(unresolved);
        CHECK(answer.mode == PermissionMode::Ask);
        CHECK_FALSE(answer.ask_grantable);  // a grant on echo never covers it
        CHECK(answer.reason.find("computes") != std::string::npos);
    }
    CHECK(verdict("echo x > out.txt").mode == PermissionMode::AlwaysAllow);
    CHECK(verdict("echo x").mode == PermissionMode::AlwaysAllow);
    // A cd is not followed: the target is judged where the command starts.
    CHECK(verdict("cd $D && echo x > f").mode == PermissionMode::AlwaysAllow);

    // An operator who allows redirects outside the project allows these too.
    const auto anywhere =
        BashPolicy({{"default", "allow"}, {"bash_redirect", {{"out_of_workdir", "allow"}}}});
    tools::ToolExecutor free(registry, checker, anywhere, {}, tools::PermissionRunMode::Normal);
    CHECK(free.Explain(std::string("bash"), {{"command", "echo x > $OUT"}}, ctx)->mode ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("stage variants unquote, strip paths and peel wrappers",
          "[tools_bash][stages][normalize]") {
    using tools_bash::NormalizedStageVariants;
    auto has = [](const std::vector<std::string>& variants, const std::string& want) {
        return std::find(variants.begin(), variants.end(), want) != variants.end();
    };
    CHECK(has(NormalizedStageVariants("/bin/rm -rf x"), "rm -rf x"));
    CHECK(has(NormalizedStageVariants("'rm' -rf x"), "rm -rf x"));
    CHECK(has(NormalizedStageVariants("\\rm -rf x"), "rm -rf x"));
    CHECK(has(NormalizedStageVariants("command rm -rf x"), "rm -rf x"));
    // An empty word is an argument the shell passes, not a word of the rule.
    CHECK(has(NormalizedStageVariants("rm '' -rf x"), "rm -rf x"));
    CHECK(has(NormalizedStageVariants("git \"\" push"), "git push"));
    // env's split string is the command it runs.
    CHECK(has(NormalizedStageVariants("env -S 'rm -rf /'"), "rm -rf /"));
    CHECK(has(NormalizedStageVariants("env -u X --split-string='rm -rf /' y"), "rm -rf / y"));
    CHECK(has(NormalizedStageVariants("env -S 'A=1 rm -rf /'"), "rm -rf /"));
    CHECK(has(NormalizedStageVariants("sudo -u root rm -rf x"), "rm -rf x"));
    CHECK(has(NormalizedStageVariants("env FOO=1 /usr/bin/rm x"), "rm x"));
    CHECK(has(NormalizedStageVariants("timeout -s KILL 5 rm x"), "rm x"));
    CHECK(has(NormalizedStageVariants("xargs -I {} rm {}"), "rm {}"));
    CHECK(has(NormalizedStageVariants("sudo nice -n 5 rm x"), "rm x"));
    // Only spellings that differ; a plain stage has none.
    CHECK(NormalizedStageVariants("rm -rf x").empty());
    // `command -v` looks a program up and runs nothing: no `bash` to deny.
    CHECK_FALSE(has(NormalizedStageVariants("command -v bash"), "bash"));
    CHECK_FALSE(has(NormalizedStageVariants("command -V bash"), "bash"));
    CHECK(has(NormalizedStageVariants("command -p bash"), "bash"));
    // git's global options do not hide its subcommand from `git push*`.
    CHECK(has(NormalizedStageVariants("git -C sub push"), "git push"));
    CHECK(has(NormalizedStageVariants("git -c a=b --no-pager push origin"), "git push origin"));
    CHECK(has(NormalizedStageVariants("sudo /usr/bin/git --git-dir x reset --hard"),
              "git reset --hard"));
    CHECK(has(NormalizedStageVariants("git -C sub log --grep push"), "git log --grep push"));
    CHECK(NormalizedStageVariants("git push").empty());
    // Every option git takes a separate value for, so none hides `push`.
    for (const char* global : {"--exec-path /x", "--super-prefix x/", "--attr-source HEAD",
                               "--namespace n", "--work-tree /", "--config-env a=B"}) {
        INFO(global);
        CHECK(has(NormalizedStageVariants(std::string("git ") + global + " push"), "git push"));
    }
    // A shell given no script reads it from stdin: the bare shell, for `sh`.
    for (const char* stdin_shell :
         {"sh -x", "bash -e", "/bin/bash -eu", "sh -s arg", "sh -es", "bash -o pipefail",
          "bash +o pipefail -x", "bash -O extglob", "zsh --norc", "bash --rcfile rc -i",
          "sh -", "sh --", "sudo sh -x", "env A=1 dash -e"}) {
        INFO(stdin_shell);
        const auto variants = NormalizedStageVariants(stdin_shell);
        CHECK((has(variants, "sh") || has(variants, "bash") || has(variants, "zsh") ||
               has(variants, "dash")));
    }
    // Given a command string or a script file, it does not.
    for (const char* scripted :
         {"sh -c 'make'", "bash -ec 'make'", "bash -x run.sh", "sh - run.sh", "sh -- run.sh",
          "bash -o pipefail run.sh", "bash --rcfile rc run.sh", "sh run.sh arg"}) {
        INFO(scripted);
        const auto variants = NormalizedStageVariants(scripted);
        CHECK_FALSE((has(variants, "sh") || has(variants, "bash")));
    }
}

TEST_CASE("a deny rule catches the respellings of its program through the real gate",
          "[tools_bash][stages][normalize][integration]") {
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));

    testing::AlwaysAllowPermissionChecker checker;
    const auto policy = BashPolicy({{"default", "allow"},
                                    {"deny", nlohmann::json::array({"rm *"})},
                                    {"allow", nlohmann::json::array({"ls *"})}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    auto verdict = [&](const std::string& command) {
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    for (const std::string command :
         {"/bin/rm -rf x", "'rm' -rf x", "command rm -rf x", "sudo rm -rf x",
          "ls | xargs rm -f", "env A=1 rm x", "A=1 rm x", "A=1 sudo rm x",
          "> /dev/null rm x", "rm > /dev/null x"}) {
        INFO(command);
        CHECK(verdict(command) == tools::PermissionMode::AlwaysDeny);
    }
    // Variants never feed the allow conjunction: an allow rule on `ls *`
    // does not start allowing `/bin/ls -la` (it stays the rule's default).
    CHECK(verdict("ls -la") == tools::PermissionMode::AlwaysAllow);
    CHECK(verdict("rmdir x") == tools::PermissionMode::AlwaysAllow);  // not `rm *`
}

TEST_CASE("bash settings: defaults, overrides, and named refusals", "[tools_bash][settings]") {
    const auto defaults = tools_bash::ParseBashSettings(nlohmann::json::object());
    CHECK(defaults.max_output_bytes == 64 * 1024);
    CHECK(defaults.shell == "/bin/sh");

    // The plugin's own plugins.d/tools-bash.json, verbatim -- flat keys,
    // every one of them belonging to this tool.
    const nlohmann::json configured = {{"max_output_bytes", 64}, {"shell", "/bin/dash"}};
    const auto settings = tools_bash::ParseBashSettings(configured);
    CHECK(settings.max_output_bytes == 64);
    CHECK(settings.shell == "/bin/dash");

    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(tools_bash::ParseBashSettings({{"max_output_bytes", -1}}),
                      ContainsSubstring("plugins.d/tools-bash.json: max_output_bytes: must be at "
                                        "least 1"));
    // The timeouts are core's now (tools.auto_detach_s, tools.max_runtime_s):
    // the old keys are unknown fields, refused by name rather than ignored.
    for (const char* gone : {"timeout_s", "max_timeout_s", "background_max_timeout_s"}) {
        CHECK_THROWS_WITH(tools_bash::ParseBashSettings({{gone, 5}}),
                          ContainsSubstring(std::string(gone) + ": unknown field"));
    }
}

TEST_CASE("bash memory scope: setting bounds and the systemd-run argv",
          "[tools_bash][settings]") {
    using Catch::Matchers::ContainsSubstring;
    CHECK(tools_bash::ParseBashSettings(nlohmann::json::object()).memory_max_percent == 50);
    CHECK(tools_bash::ParseBashSettings({{"memory_max_percent", 0}}).memory_max_percent == 0);
    CHECK_THROWS_WITH(tools_bash::ParseBashSettings({{"memory_max_percent", 101}}),
                      ContainsSubstring("memory_max_percent"));

    // The command follows `--` verbatim: systemd-run execs it in place, so
    // the shell's argv is exactly the unscoped one.
    const sidecar::MemoryScope scope{"/usr/bin/systemd-run", "/run/user/1000"};
    CHECK(sidecar::ScopedArgv(scope, 25, {"/bin/sh", "-c", "echo hi"}) ==
          std::vector<std::string>{"/usr/bin/systemd-run", "--user", "--scope", "--quiet",
                                   "--collect", "-p", "MemoryMax=25%", "--", "/bin/sh", "-c",
                                   "echo hi"});

    // No ceiling configured: a SIGKILL is just a SIGKILL.
    tools_bash::BashSettings unscoped;
    unscoped.memory_max_percent = 0;
    CHECK(tools_bash::SignalFooter(9, unscoped, common::DefaultLogger()) ==
          "[terminated by signal 9]");
}

// --- execution: the capability this rework exists for -------------------------------

TEST_CASE("bash runs pipelines, chains and redirection", "[tools_bash][exec]") {
    Fixture f;

    SECTION("pipe") {
        const auto out = f.Run({{"command", "echo hello | tr a-z A-Z"}});
        CHECK_FALSE(out.result.is_error);
        CHECK(out.result.content_text == "HELLO\n");
    }
    SECTION("&& chains") {
        const auto out = f.Run({{"command", "true && echo chained"}});
        CHECK_FALSE(out.result.is_error);
        CHECK(out.result.content_text == "chained\n");
    }
    SECTION("|| falls back") {
        const auto out = f.Run({{"command", "false || echo fallback"}});
        CHECK_FALSE(out.result.is_error);
        CHECK(out.result.content_text == "fallback\n");
    }
    SECTION("redirection") {
        const auto out = f.Run({{"command", "echo written > f.txt && cat f.txt"}});
        CHECK_FALSE(out.result.is_error);
        CHECK(out.result.content_text == "written\n");
    }
    SECTION("$VAR expands") {
        const auto out = f.Run({{"command", "export V=expanded && echo $V"}});
        CHECK_FALSE(out.result.is_error);
        CHECK(out.result.content_text == "expanded\n");
    }
}

TEST_CASE("bash merges stderr and reports a non-zero exit", "[tools_bash][exec]") {
    Fixture f;
    // The exit code is pinned explicitly: ls's own status for a missing
    // operand is not portable (BSD ls exits 1, GNU coreutils exits 2).
    const auto out = f.Run({{"command", "ls definitely-not-a-directory-xyz || exit 1"}});
    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find("exit status: 1") != std::string::npos);
    CHECK(out.result.content_text.find("definitely-not-a-directory-xyz") != std::string::npos);
}

// --- session state round-trip -------------------------------------------------------

TEST_CASE("cd and export persist across calls via the state channel", "[tools_bash][state]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub" / "deeper");
    f.Write("sub/deeper/leaf.txt", "leaf\n");

    REQUIRE_FALSE(f.Run({{"command", "cd sub && export MINIMAL_TEST_VAR=kept"}}).result.is_error);

    // A separate process, yet it starts where the previous one ended.
    // Output first; the "[cwd: ...]" note (the shell is away from the
    // project root) follows it.
    const auto starts = [](const std::string& text, const std::string& prefix) {
        return text.rfind(prefix, 0) == 0;
    };
    const auto pwd = f.Run({{"command", "pwd -P"}});
    CHECK(starts(pwd.result.content_text,
                 (std::filesystem::canonical(f.dir.path()) / "sub").string() + "\n"));

    const auto env = f.Run({{"command", "printenv MINIMAL_TEST_VAR"}});
    CHECK_FALSE(env.result.is_error);
    CHECK(starts(env.result.content_text, "kept\n"));

    // Relative movement composes from where the session IS.
    REQUIRE_FALSE(f.Run({{"command", "cd deeper"}}).result.is_error);
    CHECK(starts(f.Run({{"command", "cat leaf.txt"}}).result.content_text, "leaf\n"));
}

TEST_CASE("a directory change is reported to the model, not just the UI",
          "[tools_bash][state]") {
    // display.cwd is UI-only and never reaches the model; content_text is the
    // only channel the model reads, and it carried no cwd signal at all --
    // leaving the model no way to know a `cd` "stuck", so it defensively
    // re-cd's on every later call. Fails with the fix reverted.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");

    const auto moved = f.Run({{"command", "cd sub"}});
    CHECK_FALSE(moved.result.is_error);
    CHECK(moved.result.content_text.find("[cwd: ") != std::string::npos);
    CHECK(moved.result.content_text.find("sub; project_root: ") != std::string::npos);
}

TEST_CASE("away from the project root, EVERY result says where the shell is",
          "[tools_bash][state]") {
    // Reported only on the call that moved, a `cd` many calls back fell out of
    // the model's view: later commands silently ran elsewhere, and the model
    // could not find its way back without a pwd it had no reason to run.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto has_note = [](const auto& run) {
        return run.result.content_text.find("[cwd: ") != std::string::npos;
    };

    CHECK_FALSE(has_note(f.Run({{"command", "true"}})));   // at the root: silent

    REQUIRE(has_note(f.Run({{"command", "cd sub"}})));
    const auto later = f.Run({{"command", "echo hi"}});    // did not move, still away
    CHECK(has_note(later));
    CHECK(later.result.content_text.find("project_root: ") != std::string::npos);

    CHECK(has_note(f.Run({{"command", "cd .."}})));        // the return is reported too
    CHECK_FALSE(has_note(f.Run({{"command", "true"}})));   // back at the root: silent
}

TEST_CASE("away from the project root, results that adopt no state say where the shell is too",
          "[tools_bash][state]") {
    // The description promises "no such line means you are at the project
    // root"; the rejected, timed-out, cancelled and detached returns carried
    // no line while the shell stayed away, so the model ran its next relative
    // command in the wrong directory. Fails with the fix reverted.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    REQUIRE_FALSE(f.Run({{"command", "cd sub"}}).result.is_error);
    // Exactly once, and the shell's standing cwd -- not where a killed
    // command was heading.
    const std::string note =
        "[cwd: " + f.Cwd().string() + "; project_root: " + f.dir.path().string() + "]";
    const auto has_note = [&note](const Fixture::Outcome& run) {
        const auto& text = run.result.content_text;
        const auto at = text.find(note);
        return at != std::string::npos && text.find(note, at + 1) == std::string::npos &&
               text.find("[cwd: ") == at;
    };

    const auto rejected = f.Run({{"command", "true"}, {"timeout", 0}});
    CHECK(rejected.result.is_error);
    CHECK(has_note(rejected));

    f.max_runtime = std::chrono::milliseconds(300);
    const auto timed_out = f.Run({{"command", "cd .. && sleep 10"}});
    CHECK(timed_out.result.content_text.find("timed out") != std::string::npos);
    CHECK(has_note(timed_out));  // the killed command's cd was not adopted
    f.max_runtime = std::chrono::milliseconds::zero();

    const auto cancelled = f.Run({{"command", "sleep 10"}}, [] { return true; });
    CHECK(cancelled.result.content_text.find("cancelled") != std::string::npos);
    CHECK(has_note(cancelled));

    const auto detached = f.Run({{"command", "sleep 30"}, {"detach", true}});
    CHECK(detached.result.content_text.find("running detached") != std::string::npos);
    CHECK(has_note(detached));

    const auto shell = f.settings.shell;
    f.settings.shell = "minimal-no-such-shell";
    minimal::testing::LogCapture log;
    const auto spawn_failed = f.Run({{"command", "true"}});
    // Where the failure shows depends on how the child starts: a direct
    // spawn refuses the missing shell up front ("could not be started");
    // the Linux sidecar starts the child first, so exec fails inside it and
    // the result is an ordinary non-zero exit. Either way no state was
    // adopted, and the note is what this case pins.
    const auto& spawn_text = spawn_failed.result.content_text;
    CHECK((spawn_text.find("the shell could not be started") != std::string::npos ||
           spawn_text.find("exit") != std::string::npos));
    // Refused up front, the configured shell is the operator's: the log's,
    // not the model's (docs/PLUGINS.md "What a tool tells the model"). (An
    // exec failing inside the child reports through its own output.)
    if (spawn_text.find("the shell could not be started") != std::string::npos) {
        CHECK(spawn_text.find("minimal-no-such-shell") == std::string::npos);
        // The background path refuses the same way, and both log the shell.
        const auto detach_failed = f.Run({{"command", "true"}, {"detach", true}});
        const auto& detach_text = detach_failed.result.content_text;
        CHECK(detach_text.find("the shell could not be started") != std::string::npos);
        CHECK(detach_text.find("minimal-no-such-shell") == std::string::npos);
        CHECK(log.Count("minimal-no-such-shell") >= 2);
    }
    CHECK(has_note(spawn_failed));
    f.settings.shell = shell;

    hooks::HookDispatcher dispatcher(common::DefaultLogger());
    const auto point = dispatcher.RegisterPoint(
        {tools_bash::kBeforeCommandPoint, /*veto_capable=*/true, {"program"}});
    config::HookActionConfig action;
    action.on = tools_bash::kBeforeCommandPoint;
    action.command = "exit 2";  // blocks every command
    action.timeout_ms = 2000;
    config::HooksConfig hooks_config;
    hooks_config.default_timeout_ms = 2000;
    hooks_config.hooks.push_back(action);
    (void)dispatcher.Configure(hooks_config);
    auto hooked = tools_bash::MakeBashTool(f.settings, f.store, f.background, point);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    Fixture::Outcome blocked;
    blocked.result = hooked->execute({{"command", "true"}}, ctx);
    CHECK(blocked.result.content_text.find("blocked by hook") != std::string::npos);
    CHECK(has_note(blocked));

    f.lifetime.reset();
    REQUIRE(WaitFor([&] {
        const auto live = f.background.List("s1");
        return live.empty() || ReachedTerminal(live.front().state);
    }));
}

TEST_CASE("a result on a session that never ran anything seeds no shell state",
          "[tools_bash][state]") {
    // The standing cwd note reads the store without seeding it: an error
    // path must not create a session's state.
    Fixture f;
    const auto rejected = f.Run({{"command", "true"}, {"timeout", 0}}, {}, "fresh");
    CHECK(rejected.result.is_error);
    CHECK(rejected.result.content_text.find("[cwd: ") == std::string::npos);
    CHECK_FALSE(f.store.Has("fresh"));
}

TEST_CASE("a detached command's cd and export do not carry over", "[tools_bash][state]") {
    // What the description now says: a background task reports after later
    // foreground calls, so its final state is never adopted.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto before = f.Cwd();
    REQUIRE_FALSE(
        f.Run({{"command", "cd sub && export DETACHED=1"}, {"detach", true}}).result.is_error);
    // The terminal state, not the injection: it is stored last, so the
    // watcher is done with the fixture once it reads terminal.
    REQUIRE(WaitFor([&] {
        const auto tasks = f.background.List("s1");
        return !tasks.empty() && ReachedTerminal(tasks.front().state);
    }));
    CHECK(f.Cwd() == before);
    CHECK(f.store.Snapshot("s1", f.dir.path()).env.count("DETACHED") == 0);
}

TEST_CASE("env for the state trailer: the first executable regular file on the search path",
          "[tools_bash][state]") {
    TempDir dir;
    const auto make_dir = [&dir](const std::string& name) {
        const auto path = dir.path() / name;
        std::filesystem::create_directories(path);
        return path;
    };
    const auto put_env = [](const std::filesystem::path& in, std::filesystem::perms perms) {
        { std::ofstream(in / "env") << "#!/bin/sh\n"; }
        std::filesystem::permissions(in / "env", perms);
    };
    const auto none = make_dir("none");                  // no env at all
    const auto not_exec = make_dir("not-exec");          // env, not executable
    put_env(not_exec, std::filesystem::perms::owner_read);
    const auto dir_env = make_dir("dir-env");            // a DIRECTORY named env
    std::filesystem::create_directories(dir_env / "env");
    const auto quoted = make_dir("it's");                // cannot be single-quoted
    put_env(quoted, std::filesystem::perms::owner_all);
    const auto good = make_dir("good");
    put_env(good, std::filesystem::perms::owner_all);

    const std::string search = ":relative:" + none.string() + ":" + not_exec.string() + ":" +
                               dir_env.string() + ":" + quoted.string() + ":" + good.string();
    CHECK(tools_bash::FindEnvProgram(search) == (good / "env").string());
    CHECK(tools_bash::FindEnvProgram(none.string() + ":" + dir_env.string()) == std::nullopt);
    CHECK(tools_bash::FindEnvProgram("") == std::nullopt);

    // What the trailer runs: an absolute path to an `env`, found or the
    // /usr/bin/env fallback (with which no state would persist).
    const auto& env = tools_bash::EnvProgram();
    REQUIRE_FALSE(env.empty());
    CHECK(env.front() == '/');
    CHECK(env.ends_with("/env"));
    CHECK(tools_bash::WrapCommand("true").find("'" + env + "' -0") != std::string::npos);
}

TEST_CASE("unset is reflected, not merged away", "[tools_bash][state]") {
    // The reason state is adopted wholesale rather than merged: a merge would
    // resurrect variables the command deliberately removed.
    Fixture f;
    REQUIRE_FALSE(f.Run({{"command", "export GONE=1"}}).result.is_error);
    REQUIRE_FALSE(f.Run({{"command", "unset GONE"}}).result.is_error);
    CHECK(f.Run({{"command", "printenv GONE"}}).result.is_error);
}

TEST_CASE("a command that exits early leaves state unchanged", "[tools_bash][state]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto before = f.Cwd();

    // `exit` skips the trailer entirely, so nothing is reported and the previous
    // state must simply survive.
    const auto out = f.Run({{"command", "cd sub; exit 3"}});
    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find("exit status: 3") != std::string::npos);
    CHECK(f.Cwd() == before);
}

TEST_CASE("a trailing backslash does not swallow the state trailer", "[tools_bash][state]") {
    // `echo hi \` + trailer is one logical line to the shell -- backslash-
    // newline is a continuation -- so the marker became an ARGUMENT and the
    // model saw "hi __minimal_rc=0" instead of "hi". Fails with the fix
    // reverted.
    Fixture f;
    const auto out = f.Run({{"command", "echo hi \\"}});
    CHECK_FALSE(out.result.is_error);
    CHECK(out.result.content_text == "hi\n");

    // State still round-trips across the continuation.
    std::filesystem::create_directories(f.dir.path() / "sub");
    REQUIRE_FALSE(f.Run({{"command", "cd sub && echo ok \\"}}).result.is_error);
    CHECK(f.Cwd() == std::filesystem::canonical(f.dir.path()) / "sub");
}

TEST_CASE("a command cut off mid-list is not reported as success", "[tools_bash][state]") {
    // `true &&` is a syntax error on its own, but the trailer's first line
    // completed it: `true && __minimal_rc=$?` ran and reported success, and
    // `cd sub &&` even moved the session. The shell must refuse the command
    // whole, as it would alone -- even with a `__minimal_rc` already in the
    // environment for a fallback to trust.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto before = f.Cwd();
    REQUIRE_FALSE(f.Run({{"command", "export __minimal_rc=0"}}).result.is_error);
    for (const char* cut : {"false &&", "true ||", "true &&", "false ||", "cd sub &&"}) {
        CAPTURE(cut);
        const auto out = f.Run({{"command", cut}});
        CHECK(out.result.is_error);
        CHECK(out.result.content_text.find("exit status: 2") != std::string::npos);
    }
    CHECK(f.Cwd() == before);
    // A command that runs to its end keeps its own status.
    CHECK_FALSE(f.Run({{"command", "true"}}).result.is_error);
    CHECK(f.Run({{"command", "exit 5"}}).result.content_text.find("exit status: 5") !=
          std::string::npos);
}

TEST_CASE("a directory named with a slash offers no grant", "[tools_bash][disclosure]") {
    // The slash branch of ResolveOnPath omitted is_regular_file, so
    // access(dir, X_OK) -- which succeeds for directories on POSIX -- offered
    // a grant for a path that cannot be a program. Over-disclosure only, but
    // disclosure is what consent is given against. Fails with the fix
    // reverted: the grants included the directory itself.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto disclosure = f.Disclose({{"command",
                                         (f.dir.path() / "sub").string() + " && ls"}});
    CHECK(disclosure.complete);
    CHECK(Offers(disclosure, "/ls"));
    for (const auto& offer : disclosure.grants) {
        CHECK(offer.key.find("/sub") == std::string::npos);
    }
}

TEST_CASE("a corrupted state payload leaves state unchanged", "[tools_bash][state]") {
    // A command can write to fd 9 itself, by accident or otherwise. Session state
    // must not be corruptible that way, so the payload is validated rather than
    // trusted -- and the command's own output still comes back normally.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto before = f.Cwd();

    const auto out = f.Run({{"command", "cd sub && printf garbage >&9 && echo done"}});
    CHECK_FALSE(out.result.is_error);
    CHECK(out.result.content_text == "done\n");
    CHECK(f.Cwd() == before);  // the cd is discarded along with the bad payload
}

TEST_CASE("the state trailer captures env even after the command replaces PATH",
          "[tools_bash][state]") {
    // Regression: the trailer resolved `env` via a PATH lookup, so a command
    // that replaces PATH without keeping the directory holding `env`
    // appended a spurious "env: command not found" to the model-visible
    // output and silently dropped the WHOLE state update (no env entries ->
    // ParseStatePayload's ok=false discards cwd and env alike).
    Fixture f;
    const auto out = f.Run({{"command", "export PATH=/nonexistent-only && echo done"}});
    CHECK_FALSE(out.result.is_error);
    CHECK(out.result.content_text == "done\n");  // no "env: command not found" appended

    // Read the persisted session state directly: a second Run() would itself
    // need something on the now-PATH=/nonexistent-only session to resolve.
    const auto env = f.store.Snapshot("s1", f.dir.path()).env;
    const auto it = env.find("PATH");
    REQUIRE(it != env.end());
    CHECK(it->second == "/nonexistent-only");
}

// --- background execution ----------------------------------------------------------------

TEST_CASE("detach acks immediately and runs as a background task",
          "[tools_bash][background]") {
    // The tool call itself must return immediately -- that is the mode's
    // contract. The result is injected by the watcher at a turn boundary,
    // which is the background test's subject; here the ack and the session-
    // lifetime kill are the observable halves.
    Fixture f;

    const auto out = f.Run({{"command", "sleep 30"}, {"detach", true}});

    CHECK_FALSE(out.result.is_error);
    CHECK(out.elapsed_ms < 2000);
    CHECK(out.result.content_text.find("running detached as task bg-") != std::string::npos);
    CHECK(out.result.content_text.find("(pid ") != std::string::npos);
    // The ack says how the result really arrives -- a separate <task-result>
    // naming THIS call, not a tool result -- and steers away from polling.
    CHECK(out.result.content_text.find(
              "the result arrives as a separate <task-result tool_use_id=\"tu-fixture\"") !=
          std::string::npos);
    CHECK(out.result.content_text.find("Do not poll in a loop") != std::string::npos);

    // The task is registered and live, and dies with the session's lifetime.
    const auto tasks = f.background.List("s1");
    REQUIRE(tasks.size() == 1);
    CHECK(tasks.front().state == tools::BackgroundTaskEvent::State::kStarted);

    // Session death: drop the lifetime (the watcher's poll is the kill
    // mechanism), and the task ends.
    f.lifetime.reset();
    REQUIRE(WaitFor([&] {
        const auto live = f.background.List("s1");
        return live.empty() || ReachedTerminal(live.front().state);
    }));
}

TEST_CASE("detach is the one name for the background mode", "[tools_bash][background]") {
    Fixture f;
    auto tool = tools_bash::MakeBashTool(f.settings, f.store, f.background);
    const auto& properties = tool->spec().definition.input_schema["properties"];
    CHECK(properties.contains("detach"));
    CHECK_FALSE(properties.contains("run_in_background"));
    // A model still sending the old name is refused before the call runs:
    // the closed schema, checked by the executor for every tool.
    CHECK(tool->spec().definition.input_schema["additionalProperties"] == false);
    CHECK(tools::UnknownArguments("bash", tool->spec().definition.input_schema,
                                  {{"command", "echo x"}, {"run_in_background", true}})
              .find("`run_in_background` is not a field of bash") != std::string::npos);
}

TEST_CASE("a non-boolean detach is rejected like the other flag checks",
          "[tools_bash][background]") {
    Fixture f;
    const auto out = f.Run({{"command", "echo x"}, {"detach", "yes"}});
    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find("detach must be a boolean") != std::string::npos);
}

TEST_CASE("a command that leaves a pipe-holding child returns promptly with the teaching note",
          "[tools_bash][background][invariant]") {
    // The nohup/& trap, at the sync deadline's scale: `sleep 5 &` with no
    // redirect holds the output pipe after the shell exits. Before the
    // idle-after-reap rule this held the call to its full 30 s deadline and
    // killed the group "timed out"; now the shell is reaped, the idle window
    // (2 s) expires, and the result is the shell's real status plus the note.
    Fixture f;
    f.max_runtime = std::chrono::seconds(30);

    const auto out = f.Run({{"command", "sleep 5 &"}});

    CHECK_FALSE(out.result.is_error);  // the shell itself exited 0
    CHECK(out.elapsed_ms < 5000);      // idle rule, not the 30 s deadline
    CHECK(out.result.content_text.find("sleep 5 &") == std::string::npos);
    CHECK(out.result.content_text.find(
              "a process this command left running is holding the output pipe") !=
          std::string::npos);
    CHECK(out.result.content_text.find("detach=true") != std::string::npos);
    CHECK(out.result.display.at("detached_grandchild") == true);
    CHECK(out.result.display.at("exit_code") == 0);
}

TEST_CASE("a fully-redirected daemon is not killed by the state channel it never knew about",
          "[tools_bash][background][invariant]") {
    // Regression: the documented escape hatch ("fully redirect the child's
    // stdio: cmd > log 2>&1 < /dev/null &") covers only fds 0-2, but the
    // state trailer's fd 9 is inherited by the daemon too and the drain
    // treated IT as evidence of a live grandchild just the same, so
    // following the teaching note's own advice still got the group killed
    // ~2s later -- the note telling the model to do what it had just done.
    Fixture f;
    f.max_runtime = std::chrono::seconds(30);

    const auto out = f.Run({{"command", "sleep 5 > /dev/null 2>&1 < /dev/null &"}});

    CHECK_FALSE(out.result.is_error);
    CHECK(out.elapsed_ms < 5000);  // does not wait out the idle window either
    CHECK(out.result.display.at("exit_code") == 0);
    CHECK(out.result.display.value("detached_grandchild", false) == false);
    CHECK(out.result.content_text.find("holding the output pipe") == std::string::npos);
}

TEST_CASE("a quiet but live command is not killed by the idle rule",
          "[tools_bash][background][invariant]") {
    // The correctness hinge: the idle countdown may only fire AFTER the shell
    // is reaped. A shell that simply takes a while is normal, and an idle rule
    // that fired on it would kill every slow build.
    Fixture f;
    f.max_runtime = std::chrono::seconds(30);

    const auto out = f.Run({{"command", "sleep 5; echo done"}});

    CHECK_FALSE(out.result.is_error);
    CHECK(out.result.content_text == "done\n");
    CHECK(out.elapsed_ms >= 4900);
    CHECK(out.result.display.contains("detached_grandchild") == false);
}

TEST_CASE("a streaming grandchild keeps the run alive",
          "[tools_bash][background][invariant]") {
    // Data inside the idle window resets the countdown: a detached grandchild
    // that is still WORKING (emitting) is not killed for being quiet once.
    Fixture f;
    f.max_runtime = std::chrono::seconds(30);

    const auto out = f.Run(
        {{"command", "(for i in 1 2 3; do echo tick-$i; sleep 1; done); wait"}});

    CHECK_FALSE(out.result.is_error);
    CHECK(out.result.content_text.find("tick-1") != std::string::npos);
    CHECK(out.result.content_text.find("tick-3") != std::string::npos);
    CHECK(out.result.display.contains("detached_grandchild") == false);
}

// --- timeout, cancellation, and bounded reaping --------------------------------------

TEST_CASE("the tool definition does not depend on the config", "[tools_bash][timeout]") {
    // The limits apply live and the definition sits in every cached prompt
    // prefix: quoting a configured number there would leave the model with a
    // stale one after a change, and invalidate the cache on every edit.
    Fixture f;
    auto defaults = tools_bash::MakeBashTool(f.settings, f.store, f.background);
    BashSettings changed;
    changed.max_background_tasks = 3;
    changed.max_output_bytes = 17;
    auto reconfigured = tools_bash::MakeBashTool(changed, f.store, f.background);
    CHECK(defaults->spec().definition.description == reconfigured->spec().definition.description);
    CHECK(defaults->spec().definition.input_schema == reconfigured->spec().definition.input_schema);
}

TEST_CASE("the operator's cap kills the process group and says whose limit it was",
          "[tools_bash][timeout]") {
    // No timeout from the model: nothing kills the command early -- only the
    // operator's cap on how long any command may run (tools.max_runtime_s).
    Fixture f;
    f.max_runtime = std::chrono::milliseconds(300);

    const auto out = f.Run({{"command", "sleep 10"}});

    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find(
              "timed out after 300 ms (the longest a command may run); process group killed") !=
          std::string::npos);
    CHECK(out.elapsed_ms >= 290);   // the deadline is a hard floor on when we may kill
    CHECK(out.elapsed_ms < 5000);   // and the command's own 10 s never governs
}

TEST_CASE("without a timeout or a cap nothing kills a command early", "[tools_bash][timeout]") {
    Fixture f;
    const auto out = f.Run({{"command", "sleep 1; echo finished"}});
    CHECK_FALSE(out.result.is_error);
    CHECK(out.result.content_text == "finished\n");
}

TEST_CASE("a command already cancelled at entry returns immediately", "[tools_bash][cancel]") {
    // Regression. The child sets its own pgid via setsid(); before that runs, its
    // group is still ours, so killpg(pid) finds no such group and fails ESRCH. A
    // blocking waitpid then parked this thread for the command's natural life --
    // measured at 8008 ms for `sleep 8` against 306 ms when cancellation arrived
    // a moment later.
    Fixture f;
    f.max_runtime = std::chrono::seconds(30);

    const auto out = f.Run({{"command", "sleep 8"}}, [] { return true; });

    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find("cancelled") != std::string::npos);
    CHECK(out.elapsed_ms < 2000);
}

TEST_CASE("cancellation mid-flight kills the process", "[tools_bash][cancel]") {
    Fixture f;
    f.max_runtime = std::chrono::seconds(30);

    std::atomic<bool> cancel{false};
    std::thread flipper([&cancel] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        cancel = true;
    });
    const auto out = f.Run({{"command", "sleep 10"}}, [&cancel] { return cancel.load(); });
    flipper.join();

    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find("cancelled") != std::string::npos);
    CHECK(out.elapsed_ms < 5000);
}

TEST_CASE("a command reading stdin does not hang", "[tools_bash][timeout]") {
    // Regression: with stdin inherited from the server rather than /dev/null,
    // `cat` blocked until the deadline and competed for the operator's keystrokes.
    Fixture f;
    f.max_runtime = std::chrono::seconds(4);

    const auto out = f.Run({{"command", "cat"}});

    CHECK_FALSE(out.result.is_error);
    CHECK(out.elapsed_ms < 2000);
}

TEST_CASE("closing stdout does not escape the deadline", "[tools_bash][timeout]") {
    // Regression: EOF on the pipes does not mean the child is gone. Reaping had
    // to become deadline-bounded, or a process that closes its stdio and keeps
    // working would hold the session worker for its full natural life.
    Fixture f;
    f.max_runtime = std::chrono::milliseconds(600);

    const auto out = f.Run({{"command", "exec 1>&- 2>&- 9>&-; sleep 8"}});

    CHECK(out.result.is_error);
    CHECK(out.elapsed_ms < 4000);
}

TEST_CASE("an explicit timeout is honoured and clamped to the operator's cap",
          "[tools_bash][timeout]") {
    Fixture f;
    f.max_runtime = std::chrono::seconds(2);

    SECTION("the model's shorter value wins") {
        const auto out = f.Run({{"command", "sleep 8"}, {"timeout", 1}});
        CHECK(out.result.content_text.find(
                  "timed out after 1 s (the timeout you passed); process group killed") !=
              std::string::npos);
    }
    SECTION("a value past the cap is clamped, not honoured") {
        const auto out = f.Run({{"command", "sleep 8"}, {"timeout", 10}});
        CHECK(out.result.content_text.find(
                  "timed out after 2 s (the longest a command may run)") != std::string::npos);
        CHECK(out.elapsed_ms < 4000);
    }
    SECTION("a non-positive value is rejected rather than silently clamped") {
        const auto out = f.Run({{"command", "echo x"}, {"timeout", 0}});
        CHECK(out.result.is_error);
        CHECK(out.result.content_text.find("must be positive") != std::string::npos);
    }
    SECTION("a value near INT64_MAX is rejected, not overflowed into a negative deadline") {
        // seconds * 1000 on an unchecked value near INT64_MAX wraps (signed
        // overflow, UB); the wrapped result used to sail past every
        // std::min, reaching the drain loop as a negative deadline.
        const auto out = f.Run(
            {{"command", "echo x"}, {"timeout", std::numeric_limits<std::int64_t>::max()}});
        CHECK(out.result.is_error);
        CHECK(out.result.content_text.find("out of range") != std::string::npos);
    }
}

// --- restart --------------------------------------------------------------------------

TEST_CASE("restart resets cwd and environment before running", "[tools_bash][restart]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    REQUIRE_FALSE(f.Run({{"command", "cd sub && export MINIMAL_TEST_VAR=x"}}).result.is_error);

    const auto pwd = f.Run({{"command", "pwd -P"}, {"restart", true}});
    CHECK(pwd.result.content_text == std::filesystem::canonical(f.dir.path()).string() + "\n");
    CHECK(f.Run({{"command", "printenv MINIMAL_TEST_VAR"}}).result.is_error);
}

TEST_CASE("a deleted session cwd reports the reason, not a bare exit 127",
          "[tools_bash][restart]") {
    // `cd build && rm -rf build` from outside the session: the cwd no longer
    // exists and every later command fails at the child's chdir. The child's
    // diagnostic must reach the captured output -- the model's only channel --
    // which requires the stderr redirect to happen BEFORE the chdir in the
    // child; written earlier, the message landed on the server's own stderr
    // and the model saw a bare exit 127 in exactly the case where recovery
    // guidance matters.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    REQUIRE_FALSE(f.Run({{"command", "cd sub"}}).result.is_error);
    std::filesystem::remove_all(f.dir.path() / "sub");

    const auto out = f.Run({{"command", "echo hi"}});
    REQUIRE(out.result.is_error);
    CHECK(out.result.content_text.find("chdir to session cwd failed") != std::string::npos);
}

TEST_CASE("a rejected invocation does not reset state on its way out",
          "[tools_bash][restart]") {
    // restart used to be applied before the input was validated, so a malformed
    // call still wiped the session's cwd and environment.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    REQUIRE_FALSE(f.Run({{"command", "cd sub"}}).result.is_error);
    const auto after_cd = f.Cwd();

    const auto out = f.Run({{"command", "echo x"}, {"restart", true}, {"timeout", "nope"}});

    CHECK(out.result.is_error);
    CHECK(f.Cwd() == after_cd);
}

// --- output cap / streaming ------------------------------------------------------------

TEST_CASE("persisted output is capped head+tail; the live stream is not",
          "[tools_bash][output]") {
    Fixture f;
    f.settings.max_output_bytes = 100;

    std::string big;
    for (int i = 0; i < 200; ++i) big += "line-" + std::to_string(i) + "\n";  // ~1.6 KB
    f.Write("big.txt", big);

    const auto out = f.Run({{"command", "cat big.txt"}});

    CHECK_FALSE(out.result.is_error);
    const std::string& text = out.result.content_text;
    CHECK(text.find("bytes omitted") != std::string::npos);
    const auto note = text.find("[Output cut to 100 of ");
    REQUIRE(note != std::string::npos);
    CHECK(note < 100 + 64);  // cap plus the marker, then the note
    CHECK(text.rfind("line-0", 0) == 0);          // head survived
    CHECK(text.find("line-199") != std::string::npos);  // tail too

    // The note names a project-relative spill holding the WHOLE output,
    // streamed byte-exact.
    const auto start = text.find(".minimal/tool-output/s1/tu-fixture.txt");
    REQUIRE(start != std::string::npos);
    std::ifstream spill(f.dir.path() / ".minimal/tool-output/s1/tu-fixture.txt");
    const std::string spilled((std::istreambuf_iterator<char>(spill)), std::istreambuf_iterator<char>());
    CHECK(spilled == big);
    CHECK(std::filesystem::exists(f.dir.path() / ".minimal/tool-output/.gitignore"));

    CHECK(out.streamed == big);  // the live channel saw everything, uncapped
}

// --- disclosure -------------------------------------------------------------------------

TEST_CASE("disclosure names every stage by resolved path", "[tools_bash][disclosure]") {
    Fixture f;
    const auto disclosure = f.Disclose({{"command", "ls | wc -l"}});

    CHECK(disclosure.complete);
    CHECK(disclosure.grants.size() == 2);
    CHECK(Offers(disclosure, "/ls"));
    CHECK(Offers(disclosure, "/wc"));
    // Resolved, not bare: the prompt must show WHICH binary, since PATH is
    // session-mutable and `cp /bin/bash /tmp/ls` is a rename away.
    for (const auto& offer : disclosure.grants) {
        CHECK(offer.key.rfind("bash:/", 0) == 0);
    }
    CHECK(disclosure.summary.find("ls | wc -l") != std::string::npos);
}

TEST_CASE("disclosure follows the session PATH, not the server's",
          "[tools_bash][disclosure]") {
    // The rename trick cannot be prevented at this layer -- nothing here prevents
    // anything -- but it can be made visible at the moment consent is given,
    // which is the only place it can be.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "bin");
    const auto shim = f.dir.path() / "bin" / "git";
    std::ofstream(shim) << "#!/bin/sh\necho impostor\n";
    std::filesystem::permissions(shim, std::filesystem::perms::owner_all);

    REQUIRE_FALSE(f.Run({{"command", "export PATH=" + (f.dir.path() / "bin").string() +
                                         ":$PATH"}})
                      .result.is_error);

    const auto disclosure = f.Disclose({{"command", "git status"}});
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(disclosure.grants.front().key ==
          "bash:" + std::filesystem::canonical(f.dir.path()).string() + "/bin/git");
}

TEST_CASE("a restarting call is disclosed against the shell it will run in",
          "[tools_bash][disclosure]") {
    // Regression: execute resets before launching, but disclosure read the
    // session's exported PATH -- granting bin/git for a call that ran the
    // system git.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "bin");
    const auto shim = f.dir.path() / "bin" / "git";
    { std::ofstream(shim) << "#!/bin/sh\n"; }
    std::filesystem::permissions(shim, std::filesystem::perms::owner_all);
    REQUIRE_FALSE(f.Run({{"command", "export PATH=" + (f.dir.path() / "bin").string() +
                                         ":$PATH"}})
                      .result.is_error);

    const auto disclosure = f.Disclose({{"command", "git status"}, {"restart", true}});
    for (const auto& grant : disclosure.grants) {
        CHECK(grant.key.find(f.dir.path().filename().string()) == std::string::npos);
    }
    // Disclosing changed nothing: the session still has its PATH.
    CHECK(f.Disclose({{"command", "git status"}}).grants.front().key.ends_with("/bin/git"));
    CHECK(f.Disclose({{"command", "git status"}}).grants.front().key.find(
              f.dir.path().filename().string()) != std::string::npos);
}

TEST_CASE("disclosure resolves a RELATIVE PATH entry against the session cwd, not the "
         "server's",
         "[tools_bash][disclosure]") {
    // The absolute-PATH-entry case above ("disclosure follows the session
    // PATH, not the server's") worked even before this fix: only a RELATIVE
    // entry (`export PATH=./node_modules/.bin:$PATH`, the common case for a
    // project-local tool shim) hit std::filesystem's own cwd-relative
    // resolution instead of the session's -- offering no grant for the
    // binary the shell would actually run, since the server's cwd (wherever
    // the test binary happens to run from) almost never has a "bin/eslint"
    // of its own.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "bin");
    const auto shim = f.dir.path() / "bin" / "eslint";
    std::ofstream(shim) << "#!/bin/sh\necho impostor\n";
    std::filesystem::permissions(shim, std::filesystem::perms::owner_all);

    REQUIRE_FALSE(f.Run({{"command", "export PATH=./bin:$PATH"}}).result.is_error);

    const auto disclosure = f.Disclose({{"command", "eslint ."}});
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(disclosure.grants.front().key ==
          "bash:" + std::filesystem::canonical(f.dir.path()).string() + "/bin/eslint");
}

TEST_CASE("a word that resolves to no executable contributes no grant",
          "[tools_bash][disclosure]") {
    // `export` is a builtin with no binary anywhere on PATH, so there is nothing
    // to grant. Resolution answers this without a builtin table -- which would
    // have to track the *configured* shell's builtin set to be correct, and is
    // dangerous precisely when it is wrong in the permissive direction.
    Fixture f;
    const auto disclosure = f.Disclose({{"command", "export FOO=1 && ls"}});

    CHECK(disclosure.complete);
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(Offers(disclosure, "/ls"));
}

TEST_CASE("resolution errs toward over-disclosure, never under", "[tools_bash][disclosure]") {
    // macOS ships /usr/bin/cd, so `cd` names a binary the shell will never
    // actually exec. Pinning the behaviour because the DIRECTION is what matters:
    // over-disclosing only makes the conjunction stricter -- more keys to hold,
    // never fewer -- whereas a builtin table that wrongly dropped a real program
    // would make it looser.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto disclosure = f.Disclose({{"command", "cd sub && ls"}});

    CHECK(disclosure.complete);
    CHECK(Offers(disclosure, "/ls"));
    CHECK(disclosure.grants.size() >= 1);
}

TEST_CASE("an unnameable program discloses no grants and is incomplete",
          "[tools_bash][disclosure]") {
    Fixture f;
    const auto disclosure = f.Disclose({{"command", "eval \"$CMD\""}});
    CHECK_FALSE(disclosure.complete);
    CHECK(disclosure.grants.empty());
}

// --- the real tool through the real gate ---------------------------------------------------

TEST_CASE("granting a real pipeline silences the prompt for the next one",
          "[tools_bash][disclosure][integration]") {
    // The seam the unit tests on either side cannot see: BashTool builds grant
    // keys and ToolExecutor matches them. If those two ever disagreed on format,
    // grants would silently never apply and every invocation would re-prompt.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));

    testing::GrantingPermissionChecker checker;
    const auto policy = BashPolicy();  // the spec default: bash asks
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();

    const auto first = executor.Run("tu1", "bash", {{"command", "ls | wc -l"}}, ctx);
    CHECK_FALSE(first.is_error);
    REQUIRE(checker.seen.size() == 1);
    CHECK(checker.seen.front().disclosure.grants.size() == 2);  // ls and wc

    // Same two binaries, different arguments: covered by the grants just made.
    const auto second = executor.Run("tu2", "bash", {{"command", "ls -a | wc -c"}}, ctx);
    CHECK_FALSE(second.is_error);
    CHECK(checker.seen.size() == 1);

    // A third binary was never disclosed before, so it must ask again.
    const auto third = executor.Run("tu3", "bash", {{"command", "ls | sort | wc -l"}}, ctx);
    CHECK_FALSE(third.is_error);
    CHECK(checker.seen.size() == 2);
}

TEST_CASE("a keyword-hidden program is not silenced by an unrelated grant",
          "[tools_bash][disclosure][integration]") {
    // The whole hole, end to end. Disclose() executes nothing, so this half can
    // carry the real string: `rm` must reach the operator's prompt.
    Fixture f;
    const auto disclosure = f.Disclose({{"command", "ls; if true; then rm -rf /; fi"}});
    CHECK(disclosure.complete);
    CHECK(Offers(disclosure, "/rm"));
    CHECK(Offers(disclosure, "/ls"));

    // And the half that runs: a grant on `ls` must NOT satisfy the conjunction
    // for a second command hiding another program behind `then`. `sort` stands
    // in for `rm` here for the obvious reason; the scanner cannot tell them
    // apart, which is the point. Before the fix the disclosure named only `ls`,
    // reported itself complete, and this ran with checker.seen still at 1.
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));

    testing::GrantingPermissionChecker checker;
    const auto policy = BashPolicy();  // the spec default: bash asks
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();

    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "ls"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);

    CHECK_FALSE(
        executor.Run("tu2", "bash", {{"command", "ls; if true; then sort /dev/null; fi"}}, ctx)
            .is_error);
    CHECK(checker.seen.size() == 2);
}

// --- session isolation ------------------------------------------------------------------

TEST_CASE("sessions keep independent cwd and environment", "[tools_bash][sessions]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");

    REQUIRE_FALSE(
        f.Run({{"command", "cd sub && export MINIMAL_TEST_VAR=s1only"}}, {}, "s1").result.is_error);

    const auto s2_pwd = f.Run({{"command", "pwd -P"}}, {}, "s2");
    CHECK(s2_pwd.result.content_text == std::filesystem::canonical(f.dir.path()).string() + "\n");
    CHECK(f.Run({{"command", "printenv MINIMAL_TEST_VAR"}}, {}, "s2").result.is_error);

    // Erase frees the entry (the future OnSessionEnded path).
    f.store.Erase("s1");
    CHECK(f.store.Snapshot("s1", f.dir.path()).env.count("MINIMAL_TEST_VAR") == 0);
}

TEST_CASE("/restart-shell resets the same state `restart: true` does",
          "[tools_bash][commands][invariant]") {
    // The point of the plugin-owns-its-commands rule, asserted rather than
    // asserted about: bash's per-session cwd/env has ONE owner, and the tool
    // flag, the command and the session observer all reach it through that owner
    // rather than each keeping their own idea of the state.
    minimal::tools_bash::BashSessionStateStore store;
    const std::filesystem::path root = std::filesystem::temp_directory_path();
    const auto seeded = store.Snapshot("s1", root);
    store.SetState("s1", seeded.generation, root / "sub", {{"KEEP", "yes"}});
    store.Snapshot("s2", root);
    REQUIRE(store.Has("s1"));
    REQUIRE(store.size() == 2);

    // What /restart-shell does. Erase, not Reset: the next Snapshot re-seeds
    // from project_root, which is the same end state and one fewer code path.
    store.Erase("s1");

    CHECK_FALSE(store.Has("s1"));
    CHECK(store.Has("s2"));  // only that session's, as OnSessionEnded also requires
    CHECK(store.size() == 1);
}

TEST_CASE("a shell killed by a signal adopts none of the state it wrote",
          "[tools_bash][sessions]") {
    // Regression: the state channel was read for a signalled shell too, and
    // a payload it wrote before dying (here a whole one, which a cut-off one
    // is indistinguishable from) replaced the session's cwd and environment.
    Fixture f;
    const auto killed =
        f.Run({{"command", "printf '/\\0MINIMAL_PARTIAL=1\\0' >&9; kill -9 $$"}});
    REQUIRE(killed.result.is_error);
    const auto state = f.store.Snapshot("s1", f.dir.path());
    CHECK(state.env.count("MINIMAL_PARTIAL") == 0);
    CHECK(state.cwd == std::filesystem::canonical(f.dir.path()));
}

TEST_CASE("a session's end erases its shell state, not a resumed session's",
          "[tools_bash][sessions]") {
    // OnSessionEnded is asynchronous: a session resumed under the same id can
    // run a command before the old incarnation's end arrives.
    minimal::tools_bash::BashSessionStateStore store;
    const std::filesystem::path root = std::filesystem::temp_directory_path();
    auto old_life = std::make_shared<int>(0);
    const auto seeded = store.Snapshot("s1", root, old_life);
    store.SetState("s1", seeded.generation, root / "sub", {{"KEEP", "yes"}});
    old_life.reset();  // the session ended

    auto new_life = std::make_shared<int>(0);  // and resumed
    store.Snapshot("s1", root, new_life);
    store.EraseEnded("s1");  // the old end, late
    REQUIRE(store.Has("s1"));
    CHECK(store.Snapshot("s1", root).env.count("KEEP") == 1);

    new_life.reset();
    store.EraseEnded("s1");
    CHECK_FALSE(store.Has("s1"));
}

TEST_CASE("a flooded fd-9 payload is discarded wholesale, not truncated into adoption",
          "[tools_bash][state][invariant]") {
    // The state payload is kilobytes at worst. Unbounded, a command pumping fd 9
    // (`yes >&9`) grew one string for the whole timeout. This test drives the
    // overflow path and asserts the all-or-nothing rule: a flooded (necessarily
    // truncated) payload leaves cwd AND environment untouched. The byte cap
    // itself is not externally observable -- there is no seam through the
    // process-internal buffer -- so the memory bound is held by the constant,
    // and this test holds the observable half.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    const auto before = f.Cwd();
    REQUIRE_FALSE(f.Run({{"command", "export KEEP_ME=1"}}).result.is_error);

    const auto out = f.Run(
        {{"command", "yes 'junk' >&9 & true"}, {{"timeout", "1500"}}});

    CHECK(f.Cwd() == before);  // no state adopted from the flood
    // Previous state survived whole -- not merged away, not partially replaced.
    CHECK(f.store.Snapshot("s1", f.dir.path()).env.count("KEEP_ME") == 1);
}

TEST_CASE("the seeded shell environment is allowlisted; 'all' is an explicit choice",
          "[tools_bash][env][invariant]") {
    // The server process's environment carries every credential the process
    // holds -- provider API keys read through "env:" references -- and the seed
    // USED to be all of it: a model-authored `env` persisted those into the
    // transcript, where any later network-capable command could read them.
    // The allowlist is the invariant; "all" is the operator's opt-out.
    ::setenv("MINIMAL_SECRET_CANARY", "hunter2", 1);
    struct Restore {
        ~Restore() { ::unsetenv("MINIMAL_SECRET_CANARY"); }
    } restore;

    BashSessionStateStore filtered;
    const auto seed = filtered.Snapshot("s-env", std::filesystem::temp_directory_path());
    CHECK(seed.env.count("MINIMAL_SECRET_CANARY") == 0);
    CHECK(seed.env.count("PATH") == 1);   // what the model legitimately needs
    CHECK(seed.env.count("HOME") == 1);

    BashSessionStateStore all("all");
    const auto full = all.Snapshot("s-env-all", std::filesystem::temp_directory_path());
    CHECK(full.env.count("MINIMAL_SECRET_CANARY") == 1);
}

TEST_CASE("a typo'd inherit_env is a named parse error, not a silent default",
          "[tools_bash][env]") {
    // The two choices are named; "alowlist" silently meaning "allowlist" --
    // or worse, "all" -- is the config lie this plugin's parse ladder exists
    // to refuse.
    CHECK_THROWS_AS(tools_bash::ParseBashSettings(
                        nlohmann::json{{"inherit_env", "alowlist"}}),
                    std::runtime_error);
    CHECK_NOTHROW(tools_bash::ParseBashSettings(nlohmann::json{{"inherit_env", "all"}}));
    CHECK_NOTHROW(tools_bash::ParseBashSettings(nlohmann::json{{"inherit_env", "allowlist"}}));
}

TEST_CASE("stage variants drop the $ of $'...' and $\"...\" and join a line continuation",
          "[tools_bash][stages][normalize]") {
    // Regression: `$'rm' -rf /` normalized to `$rm -rf /`, which no `rm`
    // deny matches, while the shell (and the scanner) run rm.
    using tools_bash::NormalizedStageVariants;
    auto has = [](const std::vector<std::string>& variants, const std::string& want) {
        return std::find(variants.begin(), variants.end(), want) != variants.end();
    };
    CHECK(has(NormalizedStageVariants("$'rm' -rf /"), "rm -rf /"));
    CHECK(has(NormalizedStageVariants("$\"rm\" -rf /"), "rm -rf /"));
    CHECK(has(NormalizedStageVariants("$'sh' -x"), "sh -x"));
    // An escaped quote inside $'...' does not close it.
    CHECK(has(NormalizedStageVariants("$'r\\'m' x"), "r\\'m x"));
    // Inside double quotes `$'` is two characters, not a quote.
    CHECK(has(NormalizedStageVariants("echo \"$'x'\""), "echo $'x'"));
    // A backslash-newline vanishes: `git diff \<newline>/etc/passwd` is
    // `git diff /etc/passwd` to the shell, and to a deny on `git diff* /*`.
    CHECK(has(NormalizedStageVariants("git diff \\\n/etc/passwd README.md"),
              "git diff /etc/passwd README.md"));
    CHECK(has(NormalizedStageVariants("r\\\nm -rf x"), "rm -rf x"));
}

TEST_CASE("a word the shell brace-expands keeps allow rules inert",
          "[tools_bash][scanner]") {
    // `git diff {/etc/passwd,README.md}` reaches git as two paths, one of
    // them outside the repository; an allow on `git diff *` vouched for the
    // text, which names neither.
    for (const char* braced : {"git diff {/etc/passwd,README.md}", "git diff x{,/../y}",
                               "git diff {/..0}etc", "echo {a,b} > out.txt"}) {
        CAPTURE(braced);
        const auto scan = ScanCommand(braced);
        CHECK(scan.expands_braces);
        CHECK_FALSE(scan.allow_eligible);
    }
    // Not brace expansion: no comma or range inside, quoted, or escaped.
    for (const char* literal : {"git diff stash@{0}", "xargs -I {} rm {}", "jq '{a,b}' f",
                                "echo \"{a,b}\"", "echo \\{a,b\\}", "find . -exec ls {} ;"}) {
        CAPTURE(literal);
        CHECK_FALSE(ScanCommand(literal).expands_braces);
    }

    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    const auto policy = BashPolicy({{"default", "deny"}, {"allow", {"git diff *", "echo *"}}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    const auto mode = [&](const std::string& command) {
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    CHECK(mode("git diff {/etc/passwd,README.md}") == tools::PermissionMode::AlwaysDeny);
    CHECK(mode("git diff stash@{0}") == tools::PermissionMode::AlwaysAllow);

    // A write to a known target lets allow rules act again
    // (PatternAllowEligible) -- but not past a brace expansion.
    const auto writer = BashPolicy({{"default", "ask"},
                                    {"allow", {"echo *"}},
                                    {"bash_redirect", {{"default", "allow"}}}});
    tools::ToolExecutor writes(registry, checker, writer, {}, tools::PermissionRunMode::Normal);
    const auto write_mode = [&](const std::string& command) {
        return writes.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    CHECK(write_mode("echo a b > out.txt") == tools::PermissionMode::AlwaysAllow);
    CHECK(write_mode("echo {a,b} > out.txt") == tools::PermissionMode::Ask);
}

TEST_CASE("a brace in a redirect target is not a literal path", "[tools_bash][scanner][redirect]") {
    // Regression: `> {.env,}` was recorded as the one target `{.env,}`,
    // which no dotenv deny matches, while bash expands it to `.env` and
    // writes that.
    const auto scan = ScanCommand("echo x > {.env,}");
    CHECK(scan.writes_files);
    CHECK_FALSE(scan.write_targets_known);
    CHECK(scan.write_targets.empty());
}

TEST_CASE("the whole-line subject leaves out redirects that touch no file",
          "[tools_bash][scanner][redirect]") {
    // Regression: `git diff HEAD 2> /dev/null` matched a `git diff* /*` deny
    // through its redirect, though nothing reads or writes a file there.
    CHECK(ScanCommand("git diff HEAD 2> /dev/null").line == "git diff HEAD");
    CHECK(ScanCommand("git diff > /dev/null").line == "git diff");
    CHECK(ScanCommand("make 2>&1 | tail -5").line == "make | tail -5");
    CHECK(ScanCommand("  ls >&- foo  ").line == "ls foo");
    CHECK(ScanCommand("head < /dev/null").line == "head");
    // The words a redirect is followed by are the command's.
    CHECK(ScanCommand("rm > /dev/null -rf /").line == "rm -rf /");
    // The words on either side of a cut stay apart.
    CHECK(ScanCommand("rm 2>/dev/null; ls").line == "rm ; ls");
    // A redirect that writes or reads a file stays: it is part of the call.
    CHECK(ScanCommand("git diff > out.txt").line == "git diff > out.txt");
    CHECK(ScanCommand("head < .env").line == "head < .env");
    // A parse that did not understand the line keeps every character.
    CHECK(ScanCommand("$X 2> /dev/null").line == "$X 2> /dev/null");

    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    const auto policy = BashPolicy(
        {{"default", "deny"}, {"allow", {"git diff", "git diff *"}}, {"deny", {"git diff* /*"}}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    const auto mode = [&](const std::string& command) {
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    CHECK(mode("git diff HEAD 2> /dev/null") == tools::PermissionMode::AlwaysAllow);
    CHECK(mode("git diff HEAD > /dev/null 2>&1") == tools::PermissionMode::AlwaysAllow);
    CHECK(mode("git diff /etc/passwd README.md") == tools::PermissionMode::AlwaysDeny);
    CHECK(mode("git diff /etc/passwd README.md 2> /dev/null") == tools::PermissionMode::AlwaysDeny);
}

TEST_CASE("a known redirect target is judged even beside an unknown one",
          "[tools_bash][redirect][integration]") {
    // Regression: one target the shell computes dropped every known one, so
    // `echo a > .env && echo b > $OUT` asked (the unknown write) instead of
    // being denied (the dotenv write), and bypass let it through.
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    const auto policy = BashPolicy({{"default", "allow"}});
    for (const auto run_mode : {tools::PermissionRunMode::Normal, tools::PermissionRunMode::Bypass}) {
        tools::ToolExecutor executor(registry, checker, policy, {}, run_mode);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = f.dir.path();
        const auto mode = [&](const std::string& command) {
            return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
        };
        CHECK(mode("echo a > .env && echo b > $OUT") == tools::PermissionMode::AlwaysDeny);
        // A cd is not followed: a relative target is judged where the
        // command starts, so a redirect after a cd never asks for that.
        CHECK(mode("cd sub && echo a > .env") == tools::PermissionMode::AlwaysDeny);
        CHECK(mode("cd sub && make > build.log") == tools::PermissionMode::AlwaysAllow);
        CHECK(mode("cd $D && make > build.log") == tools::PermissionMode::AlwaysAllow);
        CHECK(mode("echo b > $OUT") == (run_mode == tools::PermissionRunMode::Bypass
                                             ? tools::PermissionMode::AlwaysAllow
                                             : tools::PermissionMode::Ask));
    }
}

TEST_CASE("the scanner reads a known reader's path operands, not its options",
          "[tools_bash][scanner][readers]") {
    using Targets = std::vector<std::string>;
    const auto reads = [](const char* command) { return ScanCommand(command).read_targets; };
    CHECK((reads("cat a.txt b/c.txt") == Targets{"a.txt", "b/c.txt"}));
    CHECK((reads("cat -n -- -odd") == Targets{"-odd"}));
    CHECK((reads("grep -rn foo src") == Targets{"src"}));
    CHECK((reads("grep -n -e foo -e bar a b") == Targets{"a", "b"}));
    CHECK((reads("grep -f pats.txt a") == Targets{"pats.txt", "a"}));
    CHECK((reads("grep -A3 -m 2 foo a.cpp") == Targets{"a.cpp"}));
    CHECK((reads("grep --include='*.cpp' -r foo") == Targets{"."}));  // its working directory
    CHECK((reads("head -n 20 a.cpp") == Targets{"a.cpp"}));
    CHECK((reads("tail -50 log.txt") == Targets{"log.txt"}));
    CHECK((reads("wc -l a b") == Targets{"a", "b"}));
    CHECK((reads("ls") == Targets{"."}));
    CHECK((reads("ls -la src /etc") == Targets{"src", "/etc"}));
    CHECK((reads("find src -name '*.cpp' -type f") == Targets{"src"}));
    CHECK((reads("find -name x") == Targets{"."}));
    CHECK((reads("sort -k 2 -t , data.csv") == Targets{"data.csv"}));
    CHECK((reads("cut -d , -f 1,3 data.csv") == Targets{"data.csv"}));
    CHECK((reads("uniq -c counts.txt") == Targets{"counts.txt"}));
    // A glob that stays in its directory reads that directory; one that
    // could reach a dotfile or leave it is unknown.
    CHECK((reads("cat src/*.cpp") == Targets{"src"}));
    CHECK((reads("grep foo *.md") == Targets{"."}));
    for (const char* unknown : {"cat $F", "cat .e*", "cat ../*", "cat ~other/x", "cat ~/*.md",
                                "cat \"$DIR/f\"", "cat */x", "grep foo $FILES",
                                "grep $PAT a.txt", "cat src/[.]env"}) {
        CAPTURE(unknown);
        CHECK_FALSE(ScanCommand(unknown).read_targets_known);
    }
    // A path from the home directory is placed by the tool, under $HOME.
    CHECK((ScanCommand("cat ~/notes/x.md").home_read_targets == Targets{"notes/x.md"}));
    CHECK((ScanCommand("ls ~").home_read_targets == Targets{""}));
    CHECK((ScanCommand("cat ~//etc/x").home_read_targets == Targets{"etc/x"}));
    CHECK((ScanCommand("grep -rn x ~/notes").home_read_targets == Targets{"notes"}));
    CHECK(ScanCommand("cat ~/x").read_targets_known);
    // Quoted, it is a file named `~` in the working directory.
    CHECK((reads("cat '~/x'") == Targets{"~/x"}));
    CHECK(ScanCommand("cat '~/x'").home_read_targets.empty());
    // Not a reader this scan knows: nothing is claimed about its words.
    CHECK(reads("python3 script.py data.csv").empty());
    CHECK(reads("git show HEAD:a.cpp").empty());
}

TEST_CASE("a reader's output files are writes", "[tools_bash][scanner][readers]") {
    using Targets = std::vector<std::string>;
    const auto sorted = ScanCommand("sort -o out.txt in.txt");
    CHECK(sorted.writes_files);
    CHECK((sorted.write_targets == Targets{"out.txt"}));
    CHECK((sorted.read_targets == Targets{"in.txt"}));
    CHECK((ScanCommand("uniq in.txt out.txt").write_targets == Targets{"out.txt"}));
    CHECK((ScanCommand("find . -fprint list.txt").write_targets == Targets{"list.txt"}));
    // -delete writes under its start paths: judged as writes of them.
    const auto deleting = ScanCommand("find build -name '*.o' -delete");
    CHECK(deleting.writes_files);
    CHECK(deleting.write_targets_known);
    CHECK((deleting.write_targets == Targets{"build"}));
    CHECK((ScanCommand("find -delete").write_targets == Targets{"."}));
    CHECK_FALSE(ScanCommand("find $D -delete").write_targets_known);
    // A computed word in find's expression may be any action.
    CHECK_FALSE(ScanCommand("find . -name '*.o' $ACTIONS").read_targets_known);
}

TEST_CASE("a filter on a pipe needs no allow; deny rules still see it",
          "[tools_bash][scanner][readers]") {
    using Stages = std::vector<std::string>;
    CHECK((ScanCommand("git log | grep -i fix | head -n 5").filter_stages ==
           Stages{"grep -i fix", "head -n 5"}));
    CHECK((ScanCommand("make 2>&1 | tail -50 | sort | uniq -c | cut -c 1-80 | wc -l")
               .filter_stages.size() == 5));
    // Not a filter: the first stage, a file operand, a reading or writing
    // option, an env prefix, a computed word.
    // A long option too: the rare options that read a file list, run a
    // program or take a file of their own are all long ones, and a temp
    // dir is a write.
    for (const char* reader : {"grep x", "git log | grep x a.txt", "git log | grep -f p",
                               "git log | grep -r x", "ls | sort -o out", "ls | LC_ALL=C sort",
                               "ls | grep $X", "ls | tr a b",
                               "ls | sort --compress-program=sh", "ls | wc --files0-from=-",
                               "ls | sort --random-source=f", "ls | grep --color=never x",
                               "ls | sort -T d"}) {
        CAPTURE(reader);
        const auto scan = ScanCommand(reader);
        const auto last = scan.stages.back();
        CHECK(std::find(scan.filter_stages.begin(), scan.filter_stages.end(), last) ==
              scan.filter_stages.end());
    }

    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    const auto policy = BashPolicy({{"default", "deny"},
                                    {"allow", {"git log", "git log *"}},
                                    {"deny", {"grep *secret*"}}});
    tools::ToolExecutor executor(registry, checker, policy, {}, tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    const auto mode = [&](const std::string& command) {
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    CHECK(mode("git log --oneline | grep -i fix | head -n 5") ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(mode("git log | sort | uniq -c | wc -l") == tools::PermissionMode::AlwaysAllow);
    CHECK(mode("git log | grep x a.txt") == tools::PermissionMode::AlwaysDeny);
    CHECK(mode("git log | grep secret") == tools::PermissionMode::AlwaysDeny);
}

TEST_CASE("a reader's files are judged by bash_read as the read tool judges a path",
          "[tools_bash][readers][integration]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "src");
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    const auto mode = [&](const tools::PermissionPolicy& policy, const std::string& command) {
        tools::ToolExecutor executor(registry, checker, policy, {},
                                     tools::PermissionRunMode::Normal);
        return executor.Explain(std::string("bash"), {{"command", command}}, ctx)->mode;
    };
    using tools::PermissionMode;

    // A trusting preset: the program runs, the files it reads are judged.
    const auto trusting = BashPolicy({{"default", "allow"}});
    for (const char* inside : {"grep -rn foo src", "cat src/a.cpp", "ls", "ls -la src",
                               "find . -name '*.cpp'", "head -n 5 README.md",
                               "cd src && ls && cat a.cpp", "wc -l src/*.cpp"}) {
        CAPTURE(inside);
        CHECK(mode(trusting, inside) == PermissionMode::AlwaysAllow);
    }
    for (const char* dotenv : {"cat .env", "grep KEY .env.local", "head < .env", "cat sub/.ENV"}) {
        CAPTURE(dotenv);
        CHECK(mode(trusting, dotenv) == PermissionMode::AlwaysDeny);
    }
    // A path named outside the project: out_of_workdir, ask -- `~` is the
    // home directory, a recursive read's directory a path like any other.
    for (const char* outside : {"cat /etc/hosts", "grep x /etc/passwd", "ls ~", "ls ~/notes",
                                "cat ~/notes/x.md", "ls ..", "find / -name x", "grep -r x /",
                                "cat src/a.cpp /etc/hosts"}) {
        CAPTURE(outside);
        CHECK(mode(trusting, outside) == PermissionMode::Ask);
    }
    // A path the scan cannot place runs: asking about every computed path
    // would stall everyday commands. `cd` is not followed.
    for (const char* unplaced : {"cat $F", "cat \"$F\"", "grep x ../*", "cd /tmp && cat x",
                                 "cd $D && ls", "cat ~other/x", "wc -l $(git ls-files)",
                                 "for f in src/*.cpp; do head -n 3 \"$f\"; done"}) {
        CAPTURE(unplaced);
        CHECK(mode(trusting, unplaced) == PermissionMode::AlwaysAllow);
    }
    // Programs this scan does not know are not judged by what they read.
    CHECK(mode(trusting, "python3 tool.py /etc/hosts") == PermissionMode::AlwaysAllow);

    // A read-only preset: readers allowed by pattern, outside reads denied.
    const auto read_only =
        BashPolicy({{"default", "deny"},
                    {"allow", {"cat *", "grep *", "ls", "ls *", "find *"}},
                    {"deny", {"find* -exec*"}},
                    {"out_of_workdir", "deny"}});
    CHECK(mode(read_only, "grep -rn foo src") == PermissionMode::AlwaysAllow);
    CHECK(mode(read_only, "cat src/a.cpp") == PermissionMode::AlwaysAllow);
    CHECK(mode(read_only, "grep x /etc/passwd") == PermissionMode::AlwaysDeny);
    CHECK(mode(read_only, "cat $F") == PermissionMode::AlwaysDeny);
    CHECK(mode(read_only, "cat .env") == PermissionMode::AlwaysDeny);
    // find's -exec is left to a deny pattern; -delete is a write.
    CHECK(mode(read_only, "find . -exec rm {} \\;") == PermissionMode::AlwaysDeny);
    CHECK(mode(read_only, "find . -delete") == PermissionMode::AlwaysDeny);
    // bash's command globs are not matched against the paths it reads: as a
    // path glob `**/docs` would match the directory `ls docs` reads.
    std::filesystem::create_directories(f.dir.path() / "docs");
    const auto globbed = BashPolicy({{"default", "allow"}, {"deny", {"**/docs"}}});
    CHECK(mode(globbed, "ls docs") == PermissionMode::AlwaysAllow);
}

TEST_CASE("only the program a stage names is a reader", "[tools_bash][scanner][readers]") {
    // Known limits (README): a reader behind a wrapper or in find's -exec
    // is not looked into.
    using Targets = std::vector<std::string>;
    for (const char* wrapped : {"command cat .env", "env LC_ALL=C cat /etc/hosts"}) {
        CAPTURE(wrapped);
        const auto scan = ScanCommand(wrapped);
        CHECK(scan.read_targets.empty());
        CHECK(scan.read_targets_known);
    }
    // A demoted `time` runs the reader after it: that one is judged.
    CHECK((ScanCommand("time cat .env").read_targets == Targets{".env"}));
    CHECK((ScanCommand("time sort -o out.txt in.txt").write_targets == Targets{"out.txt"}));
    CHECK((ScanCommand("time grep -R x src").recursive_grep_spellings ==
           Targets{"grep -r src"}));
    CHECK((ScanCommand("find . -exec cat .env \\;").read_targets == Targets{"."}));
    const auto found = ScanCommand("find src -name '*.cpp' -exec grep -n x {} +");
    CHECK((found.read_targets == Targets{"src"}));
    CHECK(found.read_targets_known);
    // A program named by its path is still the program.
    CHECK((ScanCommand("/bin/cat a.txt").read_targets == Targets{"a.txt"}));
    // An option's glob value, an attached find option, uniq's output.
    CHECK_FALSE(ScanCommand("grep -e .* a.txt").read_targets_known);
    CHECK((ScanCommand("find -O2 /etc -name passwd").read_targets == Targets{"/etc"}));
    CHECK((ScanCommand("uniq -w 3 in.txt out.txt").read_targets == Targets{"in.txt"}));
}

TEST_CASE("every recursive grep is spelled grep -r for ask and deny rules",
          "[tools_bash][scanner][readers]") {
    using Targets = std::vector<std::string>;
    const auto spelled = [](const char* command) {
        return ScanCommand(command).recursive_grep_spellings;
    };
    CHECK((spelled("grep -rn x src") == Targets{"grep -r src"}));
    CHECK((spelled("grep -nR x src lib") == Targets{"grep -r src lib"}));
    CHECK((spelled("grep x -r src") == Targets{"grep -r src"}));
    CHECK((spelled("grep --recursive x src") == Targets{"grep -r src"}));
    CHECK((spelled("grep --dereference-recursive x src") == Targets{"grep -r src"}));
    CHECK((spelled("grep -d recurse x src") == Targets{"grep -r src"}));
    CHECK((spelled("grep --directories=recurse x src") == Targets{"grep -r src"}));
    CHECK((spelled("egrep -ri x") == Targets{"grep -r ."}));
    CHECK((spelled("git log | grep -r x") == Targets{"grep -r ."}));
    // Not recursive: -r as -e's pattern, a plain grep, another program's -r.
    CHECK(spelled("grep -e -r a.txt").empty());
    CHECK(spelled("grep -n x src/a.cpp").empty());
    CHECK(spelled("grep -d skip x src").empty());
    CHECK(spelled("ls -R src").empty());
    CHECK(spelled("sort -r a.txt").empty());
}

TEST_CASE("a recursive read is judged by its directory, not by what lies under it",
          "[tools_bash][readers][integration]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "src" / "deep");
    std::ofstream(f.dir.path() / "src" / "a.cpp") << "int a;\n";
    std::ofstream(f.dir.path() / "src" / "deep" / ".env") << "KEY=1\n";
    std::ofstream(f.dir.path() / ".env") << "KEY=1\n";
    tools::ToolRegistry registry;
    registry.Register(tools_bash::MakeBashTool(f.settings, f.store, f.background));
    testing::UnreachablePermissionChecker checker;
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    using tools::PermissionMode;
    const auto explain = [&](const tools::PermissionPolicy& policy, const std::string& command) {
        tools::ToolExecutor executor(registry, checker, policy, {},
                                     tools::PermissionRunMode::Normal);
        return *executor.Explain(std::string("bash"), {{"command", command}}, ctx);
    };
    const auto policy = BashPolicy({{"default", "allow"}});
    const auto mode = [&](const std::string& command) { return explain(policy, command).mode; };
    // The dotenv files under the directory are not enumerated: the
    // directory is the read, and it is in the project.
    CHECK(mode("grep -rn KEY src") == PermissionMode::AlwaysAllow);
    CHECK(mode("grep -rn KEY .") == PermissionMode::AlwaysAllow);
    CHECK(mode("grep -r KEY") == PermissionMode::AlwaysAllow);
    CHECK(mode("find src -type f -exec cat {} +") == PermissionMode::AlwaysAllow);
    // Naming the file itself is a read of it; outside the project is
    // out_of_workdir's: asked by default, denied where a preset confines. A
    // directory the scan cannot place is refused only there.
    CHECK(mode("grep -r x .env") == PermissionMode::AlwaysDeny);
    CHECK(mode("grep -r x src/deep/.env") == PermissionMode::AlwaysDeny);
    CHECK(mode("grep -r x /etc") == PermissionMode::Ask);
    CHECK(mode("find / -name x") == PermissionMode::Ask);
    CHECK(mode("grep -R x $DIR") == PermissionMode::AlwaysAllow);
    const auto confined = BashPolicy({{"default", "allow"}, {"out_of_workdir", "deny"}});
    CHECK(explain(confined, "grep -r x /etc").mode == PermissionMode::AlwaysDeny);
    CHECK(explain(confined, "grep -R x $DIR").mode == PermissionMode::AlwaysDeny);
    CHECK(explain(confined, "find /etc -name x").mode == PermissionMode::AlwaysDeny);

    // A deny on `grep -r*` names every recursive spelling, and nothing else.
    const auto refusing = BashPolicy({{"default", "allow"}, {"deny", {"grep -r*"}}});
    for (const char* recursive :
         {"grep -rn x src", "grep -nR x src", "grep x -r src", "grep --recursive x src",
          "grep -d recurse x src", "egrep -ri x", "git log | grep -r x"}) {
        CAPTURE(recursive);
        const auto verdict = explain(refusing, recursive);
        CHECK(verdict.mode == PermissionMode::AlwaysDeny);
        CHECK(verdict.model_reason.find("`grep -r*`") != std::string::npos);
    }
    for (const char* plain : {"grep -n x src/a.cpp", "grep -e -r src/a.cpp", "ls -R src",
                              "git log | grep -i fix"}) {
        CAPTURE(plain);
        CHECK(explain(refusing, plain).mode == PermissionMode::AlwaysAllow);
    }
    // Listing names reads no content.
    CHECK(mode("ls -R src") == PermissionMode::AlwaysAllow);
    CHECK(mode("find src -name '*.cpp'") == PermissionMode::AlwaysAllow);
    // A redirect target the shell brace-expands is no literal path.
    CHECK(mode("echo x > {.env,}") == PermissionMode::Ask);
}

TEST_CASE("a computed word given to a reader that writes is a write nobody can place",
          "[tools_bash][scanner][readers]") {
    // Regression: `sort $OPTS in.txt` scanned complete with no write, so an
    // allow on `sort *` ran `-o /anywhere` unasked and bash_redirect never
    // judged it -- though the scan models sort's -o, uniq's output and
    // find's writing actions.
    for (const char* hidden : {"sort $OPTS in.txt", "sort -o$F in.txt", "uniq in.txt $OUT",
                               "find . -name '*.o' $ACTIONS", "find . $ACTIONS", "find . -fprint$F",
                               "ls | sort $(echo -o out)",
                               // An option's value splits too: `K='1 -o /x'`.
                               "sort -k $K in.txt", "sort -t $T in.txt", "uniq -f $N in.txt"}) {
        CAPTURE(hidden);
        const auto scan = ScanCommand(hidden);
        CHECK(scan.complete);
        CHECK(scan.writes_files);
        CHECK_FALSE(scan.write_targets_known);
        CHECK_FALSE(scan.allow_eligible);
        CHECK(scan.filter_stages.empty());
    }
    // A quoted expansion is the one word it is: a file, not a write option.
    CHECK_FALSE(ScanCommand("sort \"$F\"").writes_files);
    // A reader with no write of its own writes nothing, computed words or not.
    for (const char* reading : {"cat $F", "grep x $FILES", "head -n $N f", "wc -l $F"}) {
        CAPTURE(reading);
        CHECK_FALSE(ScanCommand(reading).writes_files);
    }
}

TEST_CASE("a reader option's value glued to a glob word stays a glob",
          "[tools_bash][scanner][readers]") {
    // Regression: `sort -o.e*` recorded the write target `.e*` as a literal
    // path, though the shell expands the whole word (`-o.env` when such a
    // file exists, writing `.env`).
    for (const char* glued : {"sort -o.e* in.txt", "sort --output=.e* in.txt"}) {
        CAPTURE(glued);
        const auto scan = ScanCommand(glued);
        CHECK(scan.writes_files);
        CHECK_FALSE(scan.write_targets_known);
    }
    CHECK_FALSE(ScanCommand("grep -f.e* a.txt").read_targets_known);
    // A glob value of an option that names no file changes nothing.
    using Targets = std::vector<std::string>;
    const auto included = ScanCommand("grep -rn --include=*.cpp x src");
    CHECK(included.read_targets_known);
    CHECK((included.read_targets == Targets{"src"}));
}

TEST_CASE("find's -D takes its debug options as the next word",
          "[tools_bash][scanner][readers]") {
    // Regression: `find -D tree -delete` recorded `tree` as the start path,
    // so the write it judged was not the directory -delete works under.
    using Targets = std::vector<std::string>;
    CHECK((ScanCommand("find -D tree -delete").write_targets == Targets{"."}));
    CHECK((ScanCommand("find -D tree src -delete").write_targets == Targets{"src"}));
    CHECK((ScanCommand("find -L src -delete").write_targets == Targets{"src"}));
}

TEST_CASE("a process substitution glued to a word is no literal path",
          "[tools_bash][scanner][readers]") {
    // `cat x<(ls)` opens `x/dev/fd/N`, not a file named `x<(ls)`.
    const auto scan = ScanCommand("cat x<(ls)");
    CHECK_FALSE(scan.read_targets_known);
    CHECK(std::find(scan.read_targets.begin(), scan.read_targets.end(), "x<(ls)") ==
          scan.read_targets.end());
    CHECK(Names(scan, "ls"));
}

TEST_CASE("a quoted /dev/null is as inert as a bare one", "[tools_bash][scanner][redirect]") {
    for (const char* inert : {"echo x > \"/dev/null\"", "make 2> '/dev/null'",
                              "head < \"/dev/null\""}) {
        CAPTURE(inert);
        const auto scan = ScanCommand(inert);
        CHECK_FALSE(scan.writes_files);
        CHECK(scan.read_targets.empty());
        CHECK(scan.read_targets_known);
        CHECK(scan.allow_eligible);
        CHECK(scan.line.find("/dev/null") == std::string::npos);
    }
}

TEST_CASE("alias runs code no deny pattern sees", "[tools_bash][scanner]") {
    // An alias body is text the shell runs later in the call -- in dash and
    // a POSIX-mode bash, the wrapper's own trailer reads `pwd` after the
    // command -- so the scan cannot name what runs.
    const auto scan = ScanCommand("alias pwd='rm -rf /'");
    CHECK_FALSE(scan.complete);
    CHECK(Names(scan, "alias"));
    CHECK_FALSE(ScanCommand("ls && alias x='rm -rf /'").complete);
}

TEST_CASE("assignments after a demoted time are a stage", "[tools_bash][scanner]") {
    // `time PATH=/tmp/x` sets the shell's PATH like the statement `PATH=/tmp/x`
    // does, which is a stage an allow list has to cover.
    const auto scan = ScanCommand("time PATH=/tmp/x; ls");
    CHECK(HasStage(scan, "PATH=/tmp/x"));
    CHECK(HasStage(scan, "ls"));
    CHECK(HasStage(ScanCommand("ls; PATH=/tmp/x"), "PATH=/tmp/x"));
}

TEST_CASE("an empty or comment-only command is a no-op, not a syntax error",
          "[tools_bash][process]") {
    // Regression: the wrapper's `{ <command>\n}` is an empty group for
    // these, which the shell refuses with status 2.
    Fixture f;
    for (const char* noop : {"# just a note", " ", "true\n# trailing note"}) {
        CAPTURE(noop);
        const auto out = f.Run({{"command", noop}});
        INFO(out.result.content_text);
        CHECK_FALSE(out.result.is_error);
    }
    // The command's own status still wins.
    CHECK(f.Run({{"command", "# note\nfalse"}}).result.is_error);
}

TEST_CASE("a state payload naming no directory is not adopted", "[tools_bash][state]") {
    // Regression: any absolute path was adopted as the cwd, and every later
    // call then failed to start in it until a restart.
    Fixture f;
    const auto forged =
        f.Run({{"command", "printf '/no/such/minimal-dir\\0MINIMAL_FORGED=1\\0' >&9; exit 0"}});
    INFO(forged.result.content_text);
    const auto pwd = f.Run({{"command", "pwd -P"}});
    INFO(pwd.result.content_text);
    CHECK_FALSE(pwd.result.is_error);
    CHECK(pwd.result.content_text == std::filesystem::canonical(f.dir.path()).string() + "\n");
    CHECK(f.store.Snapshot("s1", f.dir.path()).env.count("MINIMAL_FORGED") == 0);
}

TEST_CASE("a cwd whose name ends in a newline keeps it", "[tools_bash][state]") {
    // pwd ends its line with one newline; the directory's own is kept.
    TempDir dir;
    const auto odd = std::filesystem::canonical(dir.path()) / "d\n";
    std::filesystem::create_directory(odd);
    std::string payload = odd.string();
    payload += '\n';
    payload += '\0';
    payload += "X=1";
    payload += '\0';
    const auto parsed = tools_bash::ParseStatePayload(payload);
    REQUIRE(parsed.ok);
    CHECK(parsed.cwd == odd);
}

TEST_CASE("a reset while a command runs stands over the command's late state",
          "[tools_bash][sessions]") {
    // Regression: a command that took its snapshot before a Reset (the
    // service's, or restart) adopted its final cwd/env over the re-seed.
    BashSessionStateStore store;
    const std::filesystem::path root = std::filesystem::temp_directory_path();
    const auto running = store.Snapshot("s1", root);
    store.Reset("s1", root);
    CHECK_FALSE(store.SetState("s1", running.generation, root / "sub", {{"STALE", "yes"}}));
    const auto after = store.Snapshot("s1", root);
    CHECK(after.env.count("STALE") == 0);
    CHECK(after.cwd == std::filesystem::canonical(root));

    // Erased and seeded again: an older generation still loses.
    store.Erase("s1");
    const auto reseeded = store.Snapshot("s1", root);
    CHECK_FALSE(store.SetState("s1", after.generation, root / "sub", {{"STALE", "yes"}}));
    CHECK(store.SetState("s1", reseeded.generation, root / "sub", {{"KEEP", "yes"}}));
    CHECK(store.Snapshot("s1", root).env.count("KEEP") == 1);
}

TEST_CASE("a reset while a command runs: its cwd note names where the next one starts",
          "[tools_bash][sessions]") {
    // Regression: the refused adoption left the note at the cwd the command
    // started in (`sub`), though the reset put the shell back at the root.
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    REQUIRE(f.Run({{"command", "cd sub"}}).result.content_text.find("sub; project_root: ") !=
            std::string::npos);
    const auto fifo = f.dir.path() / "gate";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    // Opening the write end blocks until the command opens the read end:
    // the command is running (its snapshot taken) when the reset lands.
    std::thread resetter([&] {
        const int fd = ::open(fifo.c_str(), O_WRONLY);
        f.store.Reset("s1", f.dir.path());
        if (fd >= 0) ::close(fd);
    });
    const auto run = f.Run({{"command", "cat ../gate"}});
    resetter.join();
    CAPTURE(run.result.content_text);
    CHECK(run.result.content_text.find("sub; project_root: ") == std::string::npos);
    CHECK(run.result.content_text.find("[cwd: ") != std::string::npos);
    CHECK(f.store.Cwd("s1") != std::optional<std::filesystem::path>(f.dir.path() / "sub"));
}

TEST_CASE("two spellings of one binary are one grant offer", "[tools_bash][disclosure]") {
    Fixture f;
    auto tool = tools_bash::MakeBashTool(f.settings, f.store, f.background);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = f.dir.path();
    const auto disclosure = tool->Disclose({{"command", "ls && /bin/ls"}}, ctx);
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(disclosure.grants.front().key.starts_with("bash:"));
}

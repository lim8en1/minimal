#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "deadline.hpp"
#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/tool.hpp"

#include "minimal/commands/command.hpp"
#include "python_command.hpp"
#include "python_env.hpp"
#include "python_interpreter.hpp"
#include "python_process.hpp"
#include "python_settings.hpp"
#include "python_store.hpp"
#include "python_tools.hpp"

using namespace minimal;
using minimal::testing::TempDir;
using tools_python::ClassifyDiff;
using tools_python::Interpreter;
using tools_python::InterpreterConfig;
using tools_python::MakeEnvPlan;
using tools_python::ParsePythonSettings;
using tools_python::ParseSlice;
using tools_python::PythonSettings;
using tools_python::PythonSlice;
using tools_python::RequestHandles;
using tools_python::RequestOutcome;
using tools_python::ResolveOnPath;
using tools_python::SpecName;
using tools_python::SplitDeclared;
using tools_python::TaskStatus;
using tools_python::FormatOutcome;

namespace {

bool HavePython3() { return !ResolveOnPath("python3").empty(); }

// Process-environment scope guard (BuildChildEnv reads the real environ).
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        if (value) {
            ::setenv(name, value, 1);
        } else {
            ::unsetenv(name);
        }
    }
    ~ScopedEnv() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

// A live control block for ctx.session_lifetime -- a default weak_ptr reads as
// "session dead" and the reader would kill the interpreter instantly.
const auto kLifetimeToken = std::make_shared<const int>(1);

void WaitFor(const std::function<bool()>& predicate, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

struct Injected {
    std::vector<llm::Message> messages;
    std::mutex mu;
    // The injection is a task-result notification (the background-bash
    // shape, llm::MakeTaskResultMessage): plain TextBlocks only.
    bool Has(const std::string& needle) { return Count(needle) > 0; }

    // How many injected messages carry `needle`.
    int Count(const std::string& needle) {
        std::lock_guard<std::mutex> lock(mu);
        int count = 0;
        for (const auto& message : messages) {
            for (const auto& block : message.content) {
                if (std::holds_alternative<llm::TextBlock>(block) &&
                    std::get<llm::TextBlock>(block).text.find(needle) != std::string::npos) {
                    ++count;
                    break;
                }
            }
        }
        return count;
    }

    // A ToolResultBlock here would be a SECOND tool_result for an already
    // answered tool_use_id, which the provider APIs reject outright.
    bool AnyToolResultBlock() {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& message : messages) {
            for (const auto& block : message.content) {
                if (std::holds_alternative<llm::ToolResultBlock>(block)) return true;
            }
        }
        return false;
    }
};

// Background-task lifecycle events, kept the way Injected keeps injections.
// Shared with the emit_task_event handle, never borrowed: the interpreter
// holds that handle past the call that gave it (tools/tool.hpp: it is
// lifetime-safe) and reports an async request's end through it later. A
// handle pointing into a CtxBuilder on a returned call's stack wrote the
// death of an interpreter into whatever frame lived there by then.
struct Events {
    std::vector<tools::BackgroundTaskEvent> list;
    // How many results were staged when each terminal event arrived: the
    // producer contract (ToolContext::schedule_injection) is result first.
    std::vector<std::size_t> staged_at_end;
    std::mutex mu;

    std::vector<std::size_t> StagedAtEnd() {
        std::lock_guard<std::mutex> lock(mu);
        return staged_at_end;
    }

    std::vector<tools::BackgroundTaskEvent> Snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return list;
    }

    std::size_t Count(tools::BackgroundTaskEvent::State state) {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<std::size_t>(std::count_if(
            list.begin(), list.end(), [state](const auto& event) { return event.state == state; }));
    }
};

// ToolContext the way the agent loop would wire it (lifetime-safe handles
// included -- the reader polls session_lifetime).
struct CtxBuilder {
    tools::ToolContext ctx{common::DefaultLogger()};
    std::shared_ptr<Injected> injected = std::make_shared<Injected>();
    std::shared_ptr<Events> events = std::make_shared<Events>();

    explicit CtxBuilder(const std::filesystem::path& root, const std::string& session = "s1") {
        ctx.session_id = session;
        ctx.project_root = root;
        ctx.tool_use_id = "tu_test";
        ctx.is_cancelled = [] { return false; };
        ctx.cancel_token = std::make_shared<tools::CancelToken>();
        ctx.session_lifetime = kLifetimeToken;
        ctx.schedule_injection = [injected = injected](llm::Message message) {
            std::lock_guard<std::mutex> lock(injected->mu);
            injected->messages.push_back(std::move(message));
            return true;
        };
        ctx.emit_task_event = [events = events,
                               injected = injected](const tools::BackgroundTaskEvent& event) {
            std::size_t staged = 0;
            {
                std::lock_guard<std::mutex> lock(injected->mu);
                staged = injected->messages.size();
            }
            std::lock_guard<std::mutex> lock(events->mu);
            events->list.push_back(event);
            if (event.state != tools::BackgroundTaskEvent::State::kStarted) {
                events->staged_at_end.push_back(staged);
            }
        };
    }

    // The preset's options for the plugin, bound as a resolve binds them.
    void SetSlice(const nlohmann::json* slice) {
        const std::string key = "test";
        state = tools_python::MakeSliceBinder()(agent::PresetStateContext{key, slice});
        ctx.preset_state = state.get();
    }
    config::PresetState state;
};

}  // namespace

// --- pure logic -----------------------------------------------------------------

TEST_CASE("python_exec's description names no config concept", "[tools_python]") {
    // Model text says what to do, never where the operator configures it
    // (docs/PLUGINS.md "What a tool tells the model").
    tools_python::InterpreterStore store;
    const auto tool = tools_python::MakePythonExecTool(tools_python::PythonSettings{}, store);
    const std::string& description = tool->spec().definition.description;
    CHECK(description.find("preset") == std::string::npos);
    CHECK(description.find(".venv") != std::string::npos);
}

TEST_CASE("python settings: defaults, seconds-suffixed keys, and named refusals",
          "[tools_python][settings]") {
    const auto defaults = ParsePythonSettings(nlohmann::json::object());
    CHECK(defaults.python == "python3");
    CHECK(defaults.startup_timeout == 10);
    CHECK(defaults.max_output_bytes > 0);
    CHECK(defaults.stream_head_bytes == 256 * 1024);
    CHECK(defaults.stream_tail_bytes == 768 * 1024);
    CHECK(defaults.memory_max_percent == 50);
    CHECK(ParsePythonSettings(nlohmann::json{{"memory_max_percent", 0}}).memory_max_percent == 0);
    CHECK_THROWS(ParsePythonSettings(nlohmann::json{{"memory_max_percent", 101}}));

    const auto configured = ParsePythonSettings(nlohmann::json{
        {"python", "python3.12"}, {"startup_timeout_s", 2},
        {"stream_head_bytes", 4096}, {"stream_tail_bytes", 8192}});
    CHECK(configured.python == "python3.12");
    CHECK(configured.startup_timeout == 2);
    CHECK(configured.stream_head_bytes == 4096);
    CHECK(configured.stream_tail_bytes == 8192);

    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(ParsePythonSettings({{"startup_timeout_s", 0}}),
                      ContainsSubstring("plugins.d/tools-python.json: startup_timeout_s: must be at least 1"));
    // The wait and kill timers are core's now (tools.auto_detach_s,
    // tools.max_runtime_s): the old keys are refused by name.
    for (const char* gone : {"sync_wait_ceiling_s", "background_max_runtime_s"}) {
        CHECK_THROWS_WITH(ParsePythonSettings({{gone, 5}}),
                          ContainsSubstring(std::string(gone) + ": unknown field"));
    }
    CHECK_THROWS_WITH(ParsePythonSettings({{"python", ""}}),
                      ContainsSubstring("python: must not be empty"));
    // The pre-suffix spelling is an unknown field, not a silent no-op.
    CHECK_THROWS_WITH(ParsePythonSettings({{"startup_timeout", 2}}),
                      ContainsSubstring("startup_timeout: unknown field"));
    // install_timeout_s feeds `now() + seconds(N)`; a value past the sane
    // ceiling would overflow the nanosecond rep and wrap into the past.
    CHECK_THROWS_WITH(ParsePythonSettings({{"install_timeout_s", 9999999999LL}}),
                      ContainsSubstring("install_timeout_s: must be at most"));
}

TEST_CASE("python slice: null-safe parse of packages and requirements", "[tools_python][slice]") {
    CHECK(ParseSlice(nullptr).empty());
    const nlohmann::json null_json;
    CHECK(ParseSlice(&null_json).empty());

    const nlohmann::json slice_json = nlohmann::json{
        {"packages", nlohmann::json{"impacket", "pefile==2023.2.7"}},
        {"requirements", nlohmann::json{"requirements-dev.txt"}}};
    const auto slice = ParseSlice(&slice_json);
    REQUIRE(slice.packages.size() == 2);
    CHECK(slice.packages[1] == "pefile==2023.2.7");
    REQUIRE(slice.requirements.size() == 1);
    CHECK(slice.requirements[0] == "requirements-dev.txt");
    CHECK_FALSE(slice.empty());
}

TEST_CASE("SpecName normalizes pip distribution names", "[tools_python][diff]") {
    CHECK(SpecName("impacket") == "impacket");
    CHECK(SpecName("pefile==2023.2.7") == "pefile");
    CHECK(SpecName("PyWin32>=306") == "pywin32");
    CHECK(SpecName("some_pkg[extra]==1.0") == "some-pkg");
    CHECK(SpecName("requirements:requirements-dev.txt") == "requirements:requirements-dev.txt");
}

TEST_CASE("ClassifyDiff separates additive entries from spec conflicts",
          "[tools_python][diff]") {
    const std::vector<std::string> running{"impacket", "pefile==2023.2.7",
                                           "requirements:reqs.txt"};
    const auto empty = ClassifyDiff(running, running);
    CHECK(empty.additive.empty());
    CHECK(empty.conflicts.empty());

    // A superset is purely additive: auto-ensure territory.
    const auto additive = ClassifyDiff({running.begin(), running.end() - 1}, running);
    (void)additive;  // subset vs superset direction checked below

    const auto grown = ClassifyDiff(
        std::vector<std::string>{"impacket", "pefile==2023.2.7", "pywin32", "requirements:reqs.txt"},
        running);
    REQUIRE(grown.additive.size() == 1);
    CHECK(grown.additive[0] == "pywin32");
    CHECK(grown.conflicts.empty());

    // The same NAME with a different spec is a conflict, never an install.
    const auto conflicting = ClassifyDiff(std::vector<std::string>{"pefile==2024.1.1"}, running);
    CHECK(conflicting.additive.empty());
    REQUIRE(conflicting.conflicts.size() == 1);
    CHECK(conflicting.conflicts[0].find("pefile==2024.1.1") != std::string::npos);
    CHECK(conflicting.conflicts[0].find("pefile==2023.2.7") != std::string::npos);

    // A requirements path is part of the contract: a different path is
    // additive (installed with -r), not a conflict.
    const auto req_changed = ClassifyDiff(std::vector<std::string>{"requirements:other.txt"},
                                          running);
    REQUIRE(req_changed.additive.size() == 1);
    CHECK(req_changed.conflicts.empty());
}

TEST_CASE("SplitDeclared routes requirements: entries away from plain specs",
          "[tools_python][env]") {
    // Regression: EnsurePackages (the auto-ensure-on-preset-switch path)
    // handed every additive entry straight to pip/uv as a package spec, so a
    // "requirements:x" entry -- valid for EnsureEnvironment's own declared
    // set -- failed as an invalid requirement and errored every python_exec
    // until a clean restart. Both call sites now share this split.
    const auto split = SplitDeclared(
        {"impacket", "requirements:reqs.txt", "pefile==2023.2.7", "requirements:dev.txt"});
    CHECK((split.package_specs == std::vector<std::string>{"impacket", "pefile==2023.2.7"}));
    CHECK((split.requirement_paths == std::vector<std::string>{"reqs.txt", "dev.txt"}));

    const auto none = SplitDeclared({});
    CHECK(none.package_specs.empty());
    CHECK(none.requirement_paths.empty());
}

TEST_CASE("MakeEnvPlan: the declared contract drives venv intent", "[tools_python][env]") {
    TempDir dir;
    const PythonSettings settings;
    const auto bare = MakeEnvPlan(dir.path(), PythonSlice{}, settings);
    CHECK(bare.wants_venv == false);
    CHECK(bare.venv == dir.path() / ".venv");

    const auto declared = MakeEnvPlan(dir.path(), PythonSlice{{"impacket"}, {}}, settings);
    CHECK(declared.wants_venv == true);
    REQUIRE(declared.declared.size() == 1);
    CHECK(declared.declared[0] == "impacket");
}

TEST_CASE("BuildChildEnv inherits PATH, prepends the venv bin, and sets VIRTUAL_ENV",
          "[tools_python][env]") {
    ScopedEnv path("PATH", "/opt/kept/bin");
    TempDir dir;
    const PythonSettings settings;

    // Bare: no declared contract, no venv -- PATH passes through untouched.
    const auto bare = MakeEnvPlan(dir.path(), PythonSlice{}, settings);
    REQUIRE_FALSE(bare.wants_venv);
    const auto bare_env = BuildChildEnv(bare, settings);
    REQUIRE(bare_env.count("PATH") == 1);
    CHECK(bare_env.at("PATH") == "/opt/kept/bin");
    CHECK(bare_env.count("VIRTUAL_ENV") == 0);

    // Venv: bin first, the inherited PATH behind it.
    const auto venv = MakeEnvPlan(dir.path(), PythonSlice{{"requests"}, {}}, settings);
    REQUIRE(venv.wants_venv);
    const auto venv_env = BuildChildEnv(venv, settings);
    CHECK(venv_env.at("PATH").rfind((dir.path() / ".venv" / "bin").string() + ":", 0) == 0);
    CHECK(venv_env.at("PATH").find("/opt/kept/bin") != std::string::npos);
    CHECK(venv_env.at("VIRTUAL_ENV") == (dir.path() / ".venv").string());

    // The driver's capture knob rides along; PYTHONUNBUFFERED is deliberately
    // absent (python -I implies -E and would ignore it anyway).
    CHECK(bare_env.count("_MINIMAL_PY_CAPTURE") == 1);
    CHECK(bare_env.count("PYTHONUNBUFFERED") == 0);
}

// --- interpreter (real python3) --------------------------------------------------

TEST_CASE("the interpreter execs, evals, captures output and keeps state",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = std::map<std::string, std::string>{{"PATH", "/usr/bin:/bin:/usr/local/bin"},
                                                    {"HOME", dir.path().string()},
                                                    {"PYTHONUNBUFFERED", "1"},
                                                    {"_MINIMAL_PY_CAPTURE", "1048576"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);
    REQUIRE(error.empty());

    // eval: a trailing expression yields its repr.
    RequestHandles handles;
    handles.tool_use_id = "tu1";
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id1 = interp->Submit("1 + 1", false, handles, &submit_error);
    REQUIRE(id1.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id1, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "2");

    // exec + persistent globals: state survives across requests.
    const auto id2 = interp->Submit("greeting = 'hello'\n", false, handles, &submit_error);
    REQUIRE(id2.has_value());
    REQUIRE(interp->WaitSync(*id2, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);

    const auto id3 = interp->Submit("greeting + ' world'", false, handles, &submit_error);
    REQUIRE(id3.has_value());
    REQUIRE(interp->WaitSync(*id3, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "'hello world'");

    // stdout is captured per request; a trailing None is no result (REPL rule).
    const auto id4 = interp->Submit("print('on stdout')", false, handles, &submit_error);
    REQUIRE(id4.has_value());
    REQUIRE(interp->WaitSync(*id4, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.stdout_text == "on stdout\n");
    CHECK(outcome.result.empty());
    CHECK(outcome.ok);
}

TEST_CASE("an absurdly large max_runtime does not overflow into an immediate kill",
          "[tools_python][interpreter]") {
    // Regression: `now() + std::chrono::seconds(max_runtime_seconds)` had no
    // range check; python_tools.cpp accepted any non-negative integer, and a
    // value like 9999999999 (~317 years) overflowed the nanosecond rep and
    // wrapped to a deadline in the PAST -- the interpreter was SIGINT'd and
    // hard-killed almost immediately despite the caller asking for MORE
    // time, not less.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.tool_use_id = "tu1";
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp->Submit("'ok'", false, handles, &submit_error,
                                   /*max_runtime_seconds=*/9999999999LL);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "'ok'");
    CHECK_FALSE(outcome.deadline_interrupted);
    CHECK(interp->alive());
}

TEST_CASE("an oversized trailing repr is truncated, not left to kill the interpreter",
          "[tools_python][interpreter]") {
    // Regression: the trailing expression's repr was the only captured field
    // with no cap (stdout/stderr/result_json all respect _MINIMAL_PY_CAPTURE),
    // so a harmless expression like a big string built a protocol line past
    // the parent's 64 MiB "corrupt line" threshold, which killed the whole
    // interpreter and lost all state over a completely well-formed reply.
    // A small capture budget here reproduces the same shape without needing
    // a multi-megabyte literal.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = std::map<std::string, std::string>{{"PATH", "/usr/bin:/bin:/usr/local/bin"},
                                                    {"HOME", dir.path().string()},
                                                    {"PYTHONUNBUFFERED", "1"},
                                                    {"_MINIMAL_PY_CAPTURE", "1024"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.tool_use_id = "tu1";
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp->Submit("'x' * 5000", false, handles, &submit_error);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result.size() < 5010);           // capped, not the full ~5002-byte repr
    CHECK(outcome.result.find("truncated") != std::string::npos);
    CHECK(interp->alive());                        // the interpreter survives

    // The interpreter's state and protocol are intact for the next request.
    const auto id2 = interp->Submit("2 + 2", false, handles, &submit_error);
    REQUIRE(id2.has_value());
    REQUIRE(interp->WaitSync(*id2, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "4");
}

TEST_CASE("a trailing expression's value is returned even when statements precede it",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    RequestOutcome outcome;

    // Statements + a trailing expression: the value survives (exec-only
    // handling of the whole source would return '').
    const auto id1 = interp->Submit("x = 40\nx + 2", false, handles, &submit_error);
    REQUIRE(id1.has_value());
    REQUIRE(interp->WaitSync(*id1, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "42");

    // Statement-only code still yields ''.
    const auto id2 = interp->Submit("y = 5", false, handles, &submit_error);
    REQUIRE(id2.has_value());
    REQUIRE(interp->WaitSync(*id2, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result.empty());

    // The trailing expression is evaluated against the state the prefix built.
    const auto id3 =
        interp->Submit("def f():\n    return y\n\nf() * 2", false, handles, &submit_error);
    REQUIRE(id3.has_value());
    REQUIRE(interp->WaitSync(*id3, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "10");

    // A syntax error still fails the request honestly and the interpreter lives.
    const auto id4 = interp->Submit("def broken(:", false, handles, &submit_error);
    REQUIRE(id4.has_value());
    REQUIRE(interp->WaitSync(*id4, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.stderr_text.find("SyntaxError") != std::string::npos);
    CHECK(interp->alive());
}

TEST_CASE("a failing request reports the traceback and the interpreter survives",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp->Submit("raise ValueError('boom')", false, handles, &submit_error);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.stderr_text.find("ValueError: boom") != std::string::npos);
    CHECK(interp->alive());

    // The state (and the loop) survived the exception.
    const auto id2 = interp->Submit("'still here'", false, handles, &submit_error);
    REQUIRE(id2.has_value());
    REQUIRE(interp->WaitSync(*id2, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "'still here'");
}

TEST_CASE("input() parks until the stdin channel is fed, then the protocol survives",
          "[tools_python][interpreter][stdin]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    std::string submit_error;
    const auto id = interp->Submit("input()", false, handles, &submit_error);
    REQUIRE(id.has_value());

    // The read PARKS (no EOF sentinel): a short sync wait demotes instead of
    // the request failing.
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() +
                                                     std::chrono::milliseconds(800),
                             &outcome) == Interpreter::WaitOutcome::kDemoted);
    CHECK(interp->alive());

    // Feeding the channel completes the parked request.
    std::string write_error;
    // Raw bytes only -- the python_input TOOL appends the newline.
    CHECK(interp->WriteStdin("hello\n", &write_error) == 6);
    CHECK(write_error.empty());
    WaitFor([&] { return injected->Has("hello"); }, std::chrono::seconds(10));

    // The protocol is intact: a later request still routes correctly.
    RequestHandles plain;
    plain.session_lifetime = kLifetimeToken;
    const auto id2 = interp->Submit("2 * 21", false, plain, &submit_error);
    REQUIRE(id2.has_value());
    REQUIRE(interp->WaitSync(*id2, nullptr, std::chrono::steady_clock::now() +
                                                  std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "42");

    // A blocked read is interruptible like any blocking call.
    auto killed = std::make_shared<Injected>();
    RequestHandles killer;
    killer.session_lifetime = kLifetimeToken;
    killer.schedule_injection = [killed](llm::Message message) {
        std::lock_guard<std::mutex> lock(killed->mu);
        killed->messages.push_back(std::move(message));
        return true;
    };
    const auto id3 = interp->Submit("input()", true, killer, &submit_error);
    REQUIRE(id3.has_value());
    // No fixed sleep can promise the driver has reached input(): under load
    // it may not have read the request yet, and an interrupt then is (rightly)
    // spent as an idle one; one landing just before input()'s read() blocks
    // is only noticed by the next signal (CPython runs handlers between
    // bytecodes). Repeat until the request itself has failed -- its own
    // result, not WaitForInterrupt's classification of whatever line came
    // first, is what this test pins.
    for (int attempt = 0; attempt < 20 && !killed->Has("KeyboardInterrupt"); ++attempt) {
        const auto baseline = interp->Progress();
        interp->SoftInterrupt();
        (void)interp->WaitForInterrupt(baseline, std::chrono::seconds(5), nullptr);
        WaitFor([&] { return killed->Has("KeyboardInterrupt"); }, std::chrono::milliseconds(200));
    }
    CHECK(killed->Has("KeyboardInterrupt"));
    CHECK(interp->alive());
}

TEST_CASE("live stdout streams to the ring and to emit_output while running",
          "[tools_python][interpreter][stream]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    // Declared before the interpreter so they outlive it: its reader streams
    // into them until it stops.
    std::mutex emit_mu;
    std::string emitted;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    handles.emit_output = [&](std::string_view chunk) {
        std::lock_guard<std::mutex> lock(emit_mu);
        emitted.append(chunk);
    };
    std::string submit_error;
    const auto id =
        interp->Submit("print('streamed-line'); import time; time.sleep(30)", true, handles,
                       &submit_error);
    REQUIRE(id.has_value());

    // The delta lands in the ring (and on the operator channel) while the
    // request is still running.
    WaitFor([&] {
        return interp->ReadTaskOutput(*id, 0, 0).slice.total >= 13;
    }, std::chrono::seconds(10));
    {
        std::lock_guard<std::mutex> lock(emit_mu);
        CHECK(emitted.find("streamed-line") != std::string::npos);
    }
    const auto read = interp->ReadTaskOutput(*id, 0, 1000);
    CHECK(read.found);
    CHECK_FALSE(read.finished);
    CHECK(read.slice.text.find("streamed-line") != std::string::npos);

    interp->HardKill("test cleanup");
}

TEST_CASE("the stream ring bounds retention: gap markers, tail reads, paging",
          "[tools_python][interpreter][stream]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    settings.stream_head_bytes = 16;
    settings.stream_tail_bytes = 16;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id =
        interp->Submit("print('0123456789' * 10); import time; time.sleep(30)", true, handles,
                       &submit_error);
    REQUIRE(id.has_value());

    WaitFor([&] { return interp->ReadTaskOutput(*id, 0, 0).slice.total >= 101; },
            std::chrono::seconds(10));

    // Full read: head window + gap + tail window.
    const auto full = interp->ReadTaskOutput(*id, 0, 1000);
    CHECK(full.slice.total >= 101);
    CHECK(full.slice.lost > 0);
    CHECK(full.slice.text.find("bytes lost") != std::string::npos);
    CHECK(full.slice.text.substr(0, 16) == "0123456789012345");

    // tail:N lands on the newest bytes.
    const auto total = full.slice.total;
    const auto tail = interp->ReadTaskOutput(*id, total - 5, 5);
    CHECK(tail.slice.text == "6789\n");

    // Paging: next_offset continues where the previous read stopped.
    const auto head = interp->ReadTaskOutput(*id, 0, 4);
    CHECK(head.slice.text == "0123");
    const auto paged = interp->ReadTaskOutput(*id, head.slice.next, 4);
    CHECK(paged.slice.text == "4567");

    // Completion folds to the authoritative capture: no gaps there.
    const auto baseline2 = interp->Progress();
    interp->SoftInterrupt();
    REQUIRE(interp->WaitForInterrupt(baseline2, std::chrono::seconds(5), nullptr) ==
            Interpreter::InterruptOutcome::kResponse);
    WaitFor([&] {
        const auto r = interp->ReadTaskOutput(*id, 0, 0);
        return r.found && r.finished;
    }, std::chrono::seconds(10));
    const auto final_read = interp->ReadTaskOutput(*id, 0, 1000);
    CHECK(final_read.finished);
    CHECK(final_read.slice.lost == 0);
    CHECK(final_read.slice.text.find("0123456789") != std::string::npos);
    // A huge length on the finished capture is clamped before the add, so
    // it neither wraps past `offset` nor sends `next` backwards.
    const auto huge = interp->ReadTaskOutput(*id, 4, std::numeric_limits<std::size_t>::max());
    CHECK(huge.slice.text.substr(0, 6) == "456789");
    CHECK(huge.slice.next == huge.slice.total);
    CHECK(interp->alive());
}

TEST_CASE("StreamRing: head+tail retention, offsets, gap markers, clamping",
          "[tools_python][ring]") {
    // Small stream: fits entirely.
    {
        tools_python::StreamRing r(10, 10);
        r.Append("abcdefgh");
        const auto x = r.Read(0, 100);
        CHECK(x.text == "abcdefgh");
        CHECK(x.total == 8);
        CHECK(x.next == 8);
        CHECK(x.lost == 0);
    }
    // Single chunk bigger than the tail window: genuine gap.
    {
        tools_python::StreamRing r(4, 4);
        r.Append("abcdefghij");  // head "abcd", tail "ghij"
        const auto x = r.Read(0, 100);
        CHECK(x.text == "abcd\n[..., 2 bytes lost ...]\nghij");
        CHECK(x.lost == 2);
        const auto y = r.Read(2, 4);  // [2,6): "cd", then "ef" dropped
        CHECK(y.text == "cd\n[..., 2 bytes lost ...]\n");
        // Contiguous union when the post-head bytes fit the tail window.
        tools_python::StreamRing r2(6, 6);
        r2.Append("abcdefghij");
        CHECK(r2.Read(0, 100).text == "abcdefghij");
    }
    // Many small chunks: head + gap + tail.
    {
        std::string digits;
        for (int i = 0; i < 20; ++i) digits += char('0' + i % 10);
        tools_python::StreamRing r(4, 4);
        r.Append(digits);
        const auto x = r.Read(0, 20);
        CHECK(x.text == "0123\n[..., 12 bytes lost ...]\n6789");
        CHECK(x.lost == 12);
        CHECK(r.Read(16, 4).text == "6789");
        CHECK(r.Read(0, 4).text == "0123");
        // A text position past the marker maps to the stream, not to the
        // read's offset plus marker bytes: '7' is stream byte 17.
        CHECK(x.StreamOffsetAt(0, x.text.find('7')) == 17);
        CHECK(x.StreamOffsetAt(0, x.text.find('2')) == 2);
        const auto from_two = r.Read(2, 18);
        CHECK(from_two.StreamOffsetAt(2, from_two.text.find('3')) == 3);
        CHECK(from_two.StreamOffsetAt(2, from_two.text.find('6')) == 16);
        // The marker, leading newline included, is synthetic; the bytes
        // around it are not.
        const auto marker = x.text.find('\n');
        CHECK_FALSE(x.InMarker(marker - 1));
        CHECK(x.InMarker(marker));
        CHECK(x.InMarker(x.text.find("bytes lost")));
        CHECK_FALSE(x.InMarker(x.text.find('6')));
        // A read ending inside the gap ends on a marker too.
        const auto trailing = r.Read(2, 4);
        CHECK(trailing.InMarker(trailing.text.size() - 1));
    }
    // Read past total / empty ring / clamping.
    {
        tools_python::StreamRing r(4, 4);
        CHECK(r.Read(0, 10).next == 0);
        r.Append("abc");
        CHECK(r.Read(5, 10).next == 3);
        const auto z = r.Read(1, 100);
        CHECK(z.text == "bc");
        CHECK(z.next == 3);
    }
    // Chunks that split across the head boundary.
    {
        tools_python::StreamRing r(5, 5);
        r.Append("ab");
        r.Append("cdefghij");
        CHECK(r.Read(0, 10).text == "abcdefghij");
    }
}

TEST_CASE("structured returns: exc fields, repr results, readable tracebacks",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}, {"_MINIMAL_PY_CAPTURE", "1024"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    RequestOutcome outcome;

    const auto id = interp->Submit("raise ValueError('boom')", false, handles, &submit_error);
    REQUIRE(id.has_value());
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() +
                                                  std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.exc_type == "ValueError");
    CHECK(outcome.exc_msg == "boom");
    CHECK(outcome.stderr_text.find("ValueError: boom") != std::string::npos);
    // The formatted text names the exception class instead of a bare "failed".
    const auto text = FormatOutcome(*id, outcome, 0, 1 << 20);
    CHECK(text.find("exception: ValueError: boom") != std::string::npos);

    auto run = [&](const std::string& code) {
        const auto rid = interp->Submit(code, false, handles, &submit_error);
        REQUIRE(rid.has_value());
        REQUIRE(interp->WaitSync(*rid, nullptr,
                                 std::chrono::steady_clock::now() + std::chrono::seconds(10),
                                 &outcome) == Interpreter::WaitOutcome::kCompleted);
        return FormatOutcome(*rid, outcome, 0, 1 << 20);
    };

    // repr is the display: JSON would turn int keys into strings and tuples
    // into lists.
    const auto text2 = run("{1: 'a', 'b': (1, 2)}");
    CHECK(outcome.ok);
    CHECK(outcome.result == "{1: 'a', 'b': (1, 2)}");
    CHECK(text2.find("ok: {1: 'a', 'b': (1, 2)}") != std::string::npos);

    // A trailing None is not a result (the REPL rule): print() as the last
    // line must not append "ok: None".
    const auto text3 = run("print('hi')");
    CHECK(outcome.ok);
    CHECK(outcome.result.empty());
    CHECK(text3.find("None") == std::string::npos);
    CHECK(text3.find("hi") != std::string::npos);

    // Tracebacks show the executed source line and no driver frames.
    run("def f():\n    return 1 / 0\n\nf()");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.stderr_text.find("return 1 / 0") != std::string::npos);
    CHECK(outcome.stderr_text.find("_main") == std::string::npos);

    // ...and inspect.getsource works on a function defined by an earlier request.
    run("import inspect\ninspect.getsource(f)");
    CHECK(outcome.ok);
    CHECK(outcome.result.find("return 1 / 0") != std::string::npos);

    // A huge exception message is capped like every other field -- uncapped,
    // it produced a protocol line past the limit and killed the interpreter.
    run("raise KeyError('k' * 3000)");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.exc_msg.size() < 1500);
    CHECK(outcome.exc_msg.find("truncated") != std::string::npos);
    CHECK(interp->alive());
}

TEST_CASE("finished tasks stay visible through the completion->injection gap",
          "[tools_python][interpreter][stream]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    std::string submit_error;
    const auto id = interp->Submit("'quick'", true, handles, &submit_error);
    REQUIRE(id.has_value());
    WaitFor([&] { return injected->Has("completed"); }, std::chrono::seconds(10));

    // Delivered-and-erased under the old registry -- now the finished ring
    // keeps the task answerable for python_output.
    bool listed_finished = false;
    for (const auto& t : interp->TaskStatuses()) {
        if (t.id == *id && t.state == TaskStatus::State::kFinished) listed_finished = true;
    }
    CHECK(listed_finished);
    const auto read = interp->ReadTaskOutput(*id, 0, 100);
    CHECK(read.found);
    CHECK(read.finished);
}

TEST_CASE("a death arriving after completion does not overwrite the real result",
          "[tools_python][interpreter]") {
    // Regression: MarkDead unconditionally overwrote EVERY pending entry's
    // outcome, including a sync request DeliverResponse had already filled
    // with its real result (done=true) but whose WaitSync just hadn't run
    // yet. WaitSync's dead_ branch reads outcome straight off that object,
    // so it reported the interpreter died on a request that had actually
    // completed successfully.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.tool_use_id = "tu1";
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp->Submit("1 + 1", false, handles, &submit_error);
    REQUIRE(id.has_value());
    // Let the trivial request actually complete (done=true, unclaimed) before
    // the death -- the exact window the bug depended on. PendingIds() omits
    // done-but-unclaimed entries, so its absence IS "done".
    WaitFor(
        [&] {
            const auto ids = interp->PendingIds();
            return std::find(ids.begin(), ids.end(), *id) == ids.end();
        },
        std::chrono::seconds(10));

    interp->HardKill("simulated death after completion");

    RequestOutcome outcome;
    const auto result = interp->WaitSync(
        *id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(5), &outcome);
    CHECK(result == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "2");
    CHECK(outcome.error != "simulated death after completion");
}

TEST_CASE("HardKill is safe to call more than once for one interpreter",
          "[tools_python][interpreter]") {
    // Regression: HardKill re-ran waitpid()+killpg() on every call, even
    // after an earlier call already reaped the pid -- a pid the OS is free
    // to recycle for an unrelated process by the time a SECOND call (session
    // teardown racing an explicit kill, or a repeated destructor-path call)
    // runs. This can't observe the recycled-pid hazard directly, but it
    // pins the safe contract: a second HardKill must not hang, crash, or
    // throw on a resource the first call already released.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    interp->HardKill("first kill");
    CHECK_FALSE(interp->alive());
    interp->HardKill("second kill");  // must not hang, crash, or throw
    interp->HardKill("third kill");
    CHECK_FALSE(interp->alive());
}

TEST_CASE("executed code's raw fd 0 is not the live request pipe",
          "[tools_python][interpreter]") {
    // Regression: the driver dup'd fd 0 for its own request reader but never
    // closed or redirected the original, so a subprocess spawned by executed
    // code (or code reading fd 0 directly, bypassing sys.stdin) inherited
    // the live protocol request pipe -- consuming or blocking on the next
    // queued python_exec request frame. `os.read(0, ...)` reads the raw fd
    // directly the same way an inherited-stdin subprocess would; it must see
    // /dev/null (immediate EOF, b''), not the request pipe (which has
    // nothing available and would block this call until the deadline).
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.tool_use_id = "tu1";
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp->Submit("import os; os.read(0, 100)", false, handles, &submit_error);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    // A short deadline: if fd 0 were still the live pipe, this read blocks
    // and the case would time out (kDemoted) instead of completing.
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(5),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "b''");
}

TEST_CASE("an async request injects its result keyed to the original tool_use_id",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    auto events = std::make_shared<Events>();
    RequestHandles handles;
    handles.tool_use_id = "tu_async";
    handles.label = "41 + 1";
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    handles.emit_task_event = [events](const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(events->mu);
        events->list.push_back(event);
    };

    std::string submit_error;
    const auto id = interp->Submit("41 + 1", /*async=*/true, handles, &submit_error);
    REQUIRE(id.has_value());
    WaitFor([&] { return injected->Has("completed"); }, std::chrono::seconds(10));
    CHECK(injected->Has("[python " + *id + " completed]"));
    CHECK(injected->Has("42"));
    // Keyed to the original call as a notification, not a second tool_result.
    CHECK(injected->Has(std::string(common::kTaskResultTag) + " tool_use_id=\"tu_async\""));
    CHECK_FALSE(injected->AnyToolResultBlock());
    // And the request's row hears its end.
    WaitFor([&] { return events->Count(tools::BackgroundTaskEvent::State::kCompleted) == 1; },
            std::chrono::seconds(10));
    CHECK(events->Count(tools::BackgroundTaskEvent::State::kCompleted) == 1);
    CHECK(interp->alive());
}

TEST_CASE("a signal landing outside the request try/except does not kill the driver",
          "[tools_python][interpreter][interrupt]") {
    // Regression: only the exec/eval block was guarded against
    // KeyboardInterrupt; a SIGINT landing in response assembly (json.dumps,
    // emit()'s write+flush) or in request-line parsing escaped _main()
    // entirely and exited the driver -- losing the whole interpreter over a
    // signal that hit reply bookkeeping, not the request itself. The exact
    // window is a race that no fixed delay lands reliably, so this fires
    // SoftInterrupt at many different points relative to a fast, repeated
    // request and asserts the interpreter survives the whole run: a single
    // window miss says nothing, but the bug reproduces as death anywhere in
    // the run, and this sweeps enough iterations to hit every phase of the
    // request loop many times over.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;

    for (int i = 0; i < 15 && interp->alive(); ++i) {
        std::string submit_error;
        const auto id = interp->Submit("1 + 1", false, handles, &submit_error);
        if (!id.has_value()) break;  // died mid-loop -- caught by the CHECK below
        interp->SoftInterrupt();
        RequestOutcome outcome;
        interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(1),
                         &outcome);
    }
    CHECK(interp->alive());

    // Still serving correctly afterward -- state and protocol both intact.
    std::string submit_error;
    const auto id = interp->Submit("40 + 2", false, handles, &submit_error);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "42");
}

TEST_CASE("a soft interrupt fails the running request and preserves the interpreter",
          "[tools_python][interpreter][interrupt]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;

    // State first: the whole point of a soft interrupt is keeping it.
    const auto setup = interp->Submit("kept = 'precious'", false, handles, &submit_error);
    REQUIRE(setup.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*setup, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);

    const auto id = interp->Submit("while True: pass", false, handles, &submit_error);
    REQUIRE(id.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // let the spin start

    const auto baseline = interp->Progress();
    interp->SoftInterrupt();
    const auto landed = interp->WaitForInterrupt(baseline, std::chrono::seconds(5), nullptr);
    CHECK(landed == Interpreter::InterruptOutcome::kResponse);
    CHECK(interp->alive());

    // The interrupted request's error outcome arrives; the state written
    // before the spin survives.
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.stderr_text.find("KeyboardInterrupt") != std::string::npos);

    const auto check = interp->Submit("kept", false, handles, &submit_error);
    REQUIRE(check.has_value());
    REQUIRE(interp->WaitSync(*check, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "'precious'");
}

TEST_CASE("a soft interrupt with nothing running is reported, not lethal",
          "[tools_python][interpreter][interrupt]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    const auto baseline = interp->Progress();
    interp->SoftInterrupt();
    CHECK(interp->WaitForInterrupt(baseline, std::chrono::seconds(5), nullptr) ==
          Interpreter::InterruptOutcome::kIdleInterrupt);
    CHECK(interp->alive());

    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp->Submit("'alive'", false, handles, &submit_error);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "'alive'");
}

TEST_CASE("consecutive idle interrupts are each reported as idle, never as a response",
          "[tools_python][interpreter][interrupt]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    // The SECOND idle interrupt must read as idle too -- a sticky flag would
    // misreport it as "the running request failed with KeyboardInterrupt".
    // The grace is deliberately generous: under a parallel ctest run the
    // python child can still be BOOTING when the first SIGINT lands (imports
    // crawling under CPU contention), and a tight bound flaked as kNoReaction.
    // This test pins the outcome CLASSIFICATION, not the delivery latency --
    // a genuinely wedged interpreter still fails here, just slower.
    for (int round = 0; round < 2; ++round) {
        const auto baseline = interp->Progress();
        interp->SoftInterrupt();
        CHECK(interp->WaitForInterrupt(baseline, std::chrono::seconds(30), nullptr) ==
              Interpreter::InterruptOutcome::kIdleInterrupt);
        CHECK(interp->alive());
    }
}

TEST_CASE("a hard kill fails pending async requests and the interpreter is replaceable",
          "[tools_python][interpreter][interrupt]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    RequestHandles handles;
    handles.tool_use_id = "tu_killed";
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    std::string submit_error;
    const auto id = interp->Submit("import time; time.sleep(30)", /*async=*/true, handles,
                                   &submit_error);
    REQUIRE(id.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    interp->HardKill("test kill");
    CHECK_FALSE(interp->alive());
    WaitFor([&] { return injected->Has("test kill") || injected->Has("failed"); },
            std::chrono::seconds(10));
    CHECK(injected->Has(*id));
}

TEST_CASE("a sync request racing its move to the background is delivered exactly once",
          "[tools_python][interpreter][handoff]") {
    // The race auto-detach and alt+b open: the code finishes as the wait
    // gives up. WaitSync and the reader decide under one lock -- a finished
    // request is claimed by the wait (no injection), a demoted one is
    // injected (no claim) -- and each ordering is forced here, not timed.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    const auto handles_for = [&](const std::string& tool_use_id) {
        RequestHandles handles;
        handles.tool_use_id = tool_use_id;
        handles.session_lifetime = kLifetimeToken;
        handles.schedule_injection = [injected](llm::Message message) {
            std::lock_guard<std::mutex> lock(injected->mu);
            injected->messages.push_back(std::move(message));
            return true;
        };
        return handles;
    };
    // Answered by the driver: no longer pending (a sync result is not kept
    // in the finished ring; its wait is its only reader).
    const auto finished = [&](const std::string& id) {
        const auto ids = interp->PendingIds();
        return std::find(ids.begin(), ids.end(), id) == ids.end();
    };
    // Always asks to move: the wait's end and a press look the same here.
    const auto move = [] { return true; };

    SECTION("the result lands first: the wait claims it, nothing is injected") {
        std::string submit_error;
        const auto id = interp->Submit("'landed-first'", /*async=*/false,
                                       handles_for("tu_first"), &submit_error);
        REQUIRE(id.has_value());
        // The latch: the reader has finished it before the wait looks.
        WaitFor([&] { return finished(*id); }, std::chrono::seconds(10));
        REQUIRE(finished(*id));
        RequestOutcome outcome;
        // A deadline already past AND a move requested: still the result.
        CHECK(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now(), &outcome, move) ==
              Interpreter::WaitOutcome::kCompleted);
        CHECK(outcome.result.find("landed-first") != std::string::npos);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(injected->Count("landed-first") == 0);
    }
    for (const bool by_press : {true, false}) {
        DYNAMIC_SECTION("the move lands first (" << (by_press ? "alt+b" : "the wait's end")
                                                 << "): one injection, no claim") {
            const auto latch = dir.path() / (by_press ? "go-press" : "go-wait");
            std::string submit_error;
            const auto id = interp->Submit(
                "import os, time\nwhile not os.path.exists(" +
                    nlohmann::json(latch.string()).dump() +
                    "): time.sleep(0.01)\n'moved-first'",
                /*async=*/false, handles_for("tu_moved"), &submit_error);
            REQUIRE(id.has_value());
            RequestOutcome outcome;
            const auto waited =
                by_press ? interp->WaitSync(*id, nullptr,
                                            std::chrono::steady_clock::now() + std::chrono::hours(1),
                                            &outcome, move)
                         : interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now(),
                                            &outcome);
            CHECK(waited == (by_press ? Interpreter::WaitOutcome::kBackgrounded
                                      : Interpreter::WaitOutcome::kDemoted));
            // Only now may the code finish.
            std::ofstream(latch) << "";
            WaitFor([&] { return injected->Has("moved-first"); }, std::chrono::seconds(10));
            REQUIRE(injected->Has("moved-first"));
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            CHECK(injected->Count("moved-first") == 1);
            // Gone from the wait's side: a second wait finds nothing to claim.
            CHECK(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now(), &outcome) ==
                  Interpreter::WaitOutcome::kDead);
        }
    }
    interp->HardKill("test cleanup");
}

TEST_CASE("interpreter death while a sync request is parked delivers exactly ONE result",
          "[tools_python][interpreter][interrupt]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    RequestHandles handles;
    handles.tool_use_id = "tu_sync_dead";
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    std::string submit_error;
    const auto id = interp->Submit("import time; time.sleep(30)", /*sync=*/false, handles,
                                   &submit_error);
    REQUIRE(id.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // Park the sync wait, then kill underneath it. The sync request's delivery
    // is its OWN tool result (the woken WaitSync); an injection too would send
    // a second tool_result for the same tool_use_id -- a provider protocol
    // violation.
    // The kill waits for the wait to be PARKED, not for some sleep: a
    // WaitSync that first runs after the kill finds the request already
    // failed and gone (kDead) -- a different path -- and under a parallel run
    // a thread can take longer than any fixed sleep to get there. The
    // `background` probe is that edge: WaitSync polls it only from inside its
    // parked loop, once it holds the request.
    int outcome_kind = -1;
    bool outcome_ok = true;
    std::atomic<bool> parked{false};
    std::thread waiter([&] {
        RequestOutcome outcome;
        const auto w = interp->WaitSync(
            *id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(60), &outcome,
            [&parked] {
                parked.store(true);
                return false;
            });
        outcome_kind = static_cast<int>(w);
        outcome_ok = outcome.ok;
    });
    // CHECK, not REQUIRE: the waiter must be joined on every path (its wait
    // is deadline-bounded), and a REQUIRE would destroy it joinable.
    CHECK(minimal::testing::WaitForDeadline(std::chrono::seconds(30),
                                            [&parked] { return parked.load(); }));
    interp->HardKill("test kill");
    waiter.join();

    // The woken wait claims the death outcome; the interpreter is gone.
    CHECK(outcome_kind == static_cast<int>(Interpreter::WaitOutcome::kCompleted));
    CHECK_FALSE(outcome_ok);
    // ...and nothing was injected: the sync request's tool result is the ONLY
    // delivery for its tool_use_id.
    CHECK(injected->messages.empty());
}

TEST_CASE("a sync wait taken up after the interpreter died finds nothing to wait for",
          "[tools_python][interpreter][interrupt]") {
    // WaitSync's other death path: the death came first, failed the request
    // and dropped it, so the wait has no request -- kDead, the outcome left
    // as the caller passed it, and still no injection.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    RequestHandles handles;
    handles.tool_use_id = "tu_dead_first";
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    std::string submit_error;
    const auto id = interp->Submit("import time; time.sleep(30)", /*async=*/false, handles,
                                   &submit_error);
    REQUIRE(id.has_value());
    interp->HardKill("test kill");  // fails every pending before it returns
    REQUIRE_FALSE(interp->alive());

    RequestOutcome outcome;
    outcome.result = "untouched";
    CHECK(interp->WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(10),
                           &outcome) == Interpreter::WaitOutcome::kDead);
    CHECK(outcome.result == "untouched");
    CHECK(injected->messages.empty());
}

TEST_CASE("a sync wait that outlives its deadline DEMOTES and the result still arrives",
          "[tools_python][interpreter][demote]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()},
                  {"PYTHONUNBUFFERED", "1"}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);

    auto injected = std::make_shared<Injected>();
    RequestHandles handles;
    handles.tool_use_id = "tu_demoted";
    handles.session_lifetime = kLifetimeToken;
    handles.schedule_injection = [injected](llm::Message message) {
        std::lock_guard<std::mutex> lock(injected->mu);
        injected->messages.push_back(std::move(message));
        return true;
    };
    std::string submit_error;
    const auto id = interp->Submit("import time; time.sleep(2); 'slow result'", false, handles,
                                   &submit_error);
    REQUIRE(id.has_value());

    RequestOutcome outcome;  // unfilled on the demote path
    const auto demoted =
        interp->WaitSync(*id, nullptr,
                         std::chrono::steady_clock::now() + std::chrono::milliseconds(500),
                         &outcome);
    CHECK(demoted == Interpreter::WaitOutcome::kDemoted);
    CHECK(interp->alive());

    // The demoted request completes later and is delivered by injection.
    WaitFor([&] { return injected->Has("slow result"); }, std::chrono::seconds(15));
    CHECK(injected->Has("[python " + *id + " completed]"));
    CHECK(interp->alive());
}

// --- the tools -------------------------------------------------------------------

namespace {

struct ToolFixture {
    TempDir dir;
    tools_python::InterpreterStore store;
    PythonSettings settings;

    // Movable (shared_ptr state): tests reassign `run = f.Exec(...)` freely.
    // `events` is a snapshot taken as the call returned (fast background
    // work may already be in it); `later` is the live log, every event from
    // the call on, still filling after it returned.
    struct Run {
        tools::ToolResult result;
        std::shared_ptr<Injected> injected = std::make_shared<Injected>();
        std::vector<tools::BackgroundTaskEvent> events;
        std::shared_ptr<Events> later = std::make_shared<Events>();
    };

    Run Exec(const nlohmann::json& input, const nlohmann::json* slice = nullptr,
             const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonExecTool(settings, store);
        Run run;
        CtxBuilder builder(dir.path(), session_id);
        builder.SetSlice(slice);
        run.injected = builder.injected;
        run.later = builder.events;
        run.result = tool->execute(input, builder.ctx);
        run.events = builder.events->Snapshot();
        return run;
    }

    Run Exec(CtxBuilder& builder, const nlohmann::json& input,
             [[maybe_unused]] const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonExecTool(settings, store);
        Run run;
        run.injected = builder.injected;
        run.later = builder.events;
        run.result = tool->execute(input, builder.ctx);
        run.events = builder.events->Snapshot();
        return run;
    }

    Run Interrupt(const nlohmann::json& input, const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonInterruptTool(settings, store);
        Run run;
        CtxBuilder builder(dir.path(), session_id);
        run.injected = builder.injected;
        run.later = builder.events;
        run.result = tool->execute(input, builder.ctx);
        run.events = builder.events->Snapshot();
        return run;
    }

    Run Restart(const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonRestartTool(store);
        Run run;
        CtxBuilder builder(dir.path(), session_id);
        run.injected = builder.injected;
        run.result = tool->execute(nlohmann::json::object(), builder.ctx);
        return run;
    }

    Run Tasks(const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonTasksTool(store);
        Run run;
        CtxBuilder builder(dir.path(), session_id);
        run.injected = builder.injected;
        run.result = tool->execute(nlohmann::json::object(), builder.ctx);
        return run;
    }

    Run Output(const nlohmann::json& input, const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonOutputTool(settings, store);
        Run run;
        CtxBuilder builder(dir.path(), session_id);
        run.injected = builder.injected;
        run.later = builder.events;
        run.result = tool->execute(input, builder.ctx);
        run.events = builder.events->Snapshot();
        return run;
    }

    Run Input(const nlohmann::json& input, const std::string& session_id = "s1") {
        auto tool = tools_python::MakePythonInputTool(settings, store);
        Run run;
        CtxBuilder builder(dir.path(), session_id);
        run.injected = builder.injected;
        run.later = builder.events;
        run.result = tool->execute(input, builder.ctx);
        run.events = builder.events->Snapshot();
        return run;
    }
};

}  // namespace

TEST_CASE("python_exec starts on first use and state persists across calls",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;

    const auto first = f.Exec(nlohmann::json{{"code", "answer = 40 + 2"}, {"timeout", 10}});
    REQUIRE_FALSE(first.result.is_error);
    CHECK(first.result.content_text.find("py-") != std::string::npos);
    CHECK(first.result.content_text.find("started") != std::string::npos);

    const auto second = f.Exec(nlohmann::json{{"code", "answer"}, {"timeout", 10}});
    REQUIRE_FALSE(second.result.is_error);
    CHECK(second.result.content_text.find("42") != std::string::npos);
}

TEST_CASE("python_exec's start notice says which interpreter, not its path",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.python = ResolveOnPath("python3");  // an absolute path, as an operator sets it

    const auto run = f.Exec(nlohmann::json{{"code", "1"}, {"timeout", 10}});
    REQUIRE_FALSE(run.result.is_error);
    CAPTURE(run.result.content_text);
    CHECK(run.result.content_text.find("(system python)") != std::string::npos);
    CHECK(run.result.content_text.find(f.settings.python) == std::string::npos);
}

TEST_CASE("a ModuleNotFoundError note on the venv says to import again, not restart",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    const auto bin = f.dir.path() / ".venv" / "bin";
    std::filesystem::create_directories(bin);
    std::filesystem::create_symlink(ResolveOnPath("python3"), bin / "python");
    const auto run =
        f.Exec(nlohmann::json{{"code", "import minimal_surely_missing_module"}, {"timeout", 10}});
    REQUIRE(run.result.is_error);
    CHECK(run.result.content_text.find("runs on that venv: import again") != std::string::npos);
    CHECK(run.result.content_text.find("python_restart") == std::string::npos);
}

TEST_CASE("a ModuleNotFoundError in code running in the background carries the note too",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    const auto run = f.Exec(
        builder, nlohmann::json{{"code", "import minimal_surely_missing_module"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    WaitFor([&] { return builder.injected->Has("ModuleNotFoundError"); },
            std::chrono::seconds(15));
    REQUIRE(builder.injected->Has("ModuleNotFoundError"));
    CHECK(builder.injected->Has("uv pip install --python .venv/bin/python"));
}

TEST_CASE("python_output names an unknown task and where the tracked ones are listed",
          "[tools_python][tool][output]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    REQUIRE_FALSE(f.Exec(nlohmann::json{{"code", "1"}, {"timeout", 10}}).result.is_error);
    const auto out = f.Output(nlohmann::json{{"task_id", "py-999999"}, {"offset", 0}, {"length", 8}});
    CHECK(out.result.is_error);
    CHECK(out.result.content_text.find("no such task: py-999999") != std::string::npos);
    CHECK(out.result.content_text.find("python_tasks") != std::string::npos);
    f.Restart();
}

TEST_CASE("python_exec's start notice names the project venv, not its path",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    // An existing .venv/bin/python is what the interpreter starts on; no
    // declared packages, so nothing is created or installed.
    const auto bin = f.dir.path() / ".venv" / "bin";
    std::filesystem::create_directories(bin);
    std::filesystem::create_symlink(ResolveOnPath("python3"), bin / "python");

    const auto run = f.Exec(nlohmann::json{{"code", "1"}, {"timeout", 10}});
    REQUIRE_FALSE(run.result.is_error);
    CAPTURE(run.result.content_text);
    CHECK(run.result.content_text.find(" in the project venv]") != std::string::npos);
    CHECK(run.result.content_text.find(bin.string()) == std::string::npos);
}

TEST_CASE("python_exec: an interpreter that cannot start leaves its path to the log",
          "[tools_python][tool]") {
    // The configured interpreter path is the operator's (docs/PLUGINS.md
    // "What a tool tells the model"): the model is told to stop and say so.
    ToolFixture f;
    f.settings.python = "/nonexistent/minimal-test-python3";
    f.settings.startup_timeout = 2;  // exec fails in the child: the handshake never comes
    minimal::testing::LogCapture log;

    const auto run = f.Exec(nlohmann::json{{"code", "1"}, {"timeout", 10}});
    REQUIRE(run.result.is_error);
    CAPTURE(run.result.content_text);
    CHECK(run.result.content_text.find("could not be started") != std::string::npos);
    CHECK(run.result.content_text.find("tell the user") != std::string::npos);
    CHECK(run.result.content_text.find("minimal-test-python3") == std::string::npos);
    CHECK(run.result.content_text.find("/nonexistent") == std::string::npos);
    CHECK(log.Count("minimal-test-python3") >= 1);
}

TEST_CASE("a ModuleNotFoundError result says how to install the package",
          "[tools_python][tool]") {
    // The install steps left the description: only a model that met the
    // error needs them, and it gets them in the result.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    const auto run =
        f.Exec(nlohmann::json{{"code", "import minimal_surely_missing_module"}, {"timeout", 10}});
    REQUIRE(run.result.is_error);
    CHECK(run.result.content_text.find("ModuleNotFoundError") != std::string::npos);
    CHECK(run.result.content_text.find("uv pip install --python .venv/bin/python") !=
          std::string::npos);
    // On system python: the restart is what moves it onto the venv.
    CHECK(run.result.content_text.find("python_restart") != std::string::npos);

    // Any other failure carries no install note.
    const auto other = f.Exec(nlohmann::json{{"code", "1/0"}, {"timeout", 10}});
    REQUIRE(other.result.is_error);
    CHECK(other.result.content_text.find("uv pip install") == std::string::npos);

    // Nor does python_exec's description.
    auto tool = tools_python::MakePythonExecTool(f.settings, f.store);
    CHECK(tool->spec().definition.description.find("uv pip") == std::string::npos);
    CHECK(tool->spec().definition.description.find("ModuleNotFoundError") != std::string::npos);
}

TEST_CASE("python_exec refuses detach where no result could be delivered",
          "[tools_python][tool]") {
    // Regression: detach was accepted with no injection channel, and the
    // result was dropped at completion without a word.
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    builder.ctx.schedule_injection = nullptr;
    const auto run = f.Exec(builder, nlohmann::json{{"code", "1"}, {"detach", true}});
    CHECK(run.result.is_error);
    CHECK(run.result.content_text.find("unavailable in this session") != std::string::npos);
    CHECK(f.store.Find("s1") == nullptr);  // nothing was started
}

TEST_CASE("python_exec detach=true acknowledges and injects later", "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());

    const auto run = f.Exec(
        builder, nlohmann::json{{"code", "import time; time.sleep(1); 'bg done'"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find(
              "started. When it finishes, the result arrives as a separate <task-result") !=
          std::string::npos);
    CHECK(run.result.content_text.find("Do not poll in a loop") != std::string::npos);
    CHECK_FALSE(run.events.empty());
    CHECK(run.events.front().state == tools::BackgroundTaskEvent::State::kStarted);

    WaitFor([&] { return run.injected->Has("bg done"); }, std::chrono::seconds(15));
    CHECK(run.injected->Has("completed"));
}

TEST_CASE("a detached request stages its result before it reports its end",
          "[tools_python][tool][order]") {
    // The producer contract: whoever sees the task end finds its result
    // staged. In the other order a session read settled in between -- no
    // task live, nothing queued -- and an until-idle run ended before the
    // turn the result woke. A success and a failure, one after the other.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    using State = tools::BackgroundTaskEvent::State;

    auto run = f.Exec(builder, nlohmann::json{{"code", "'fine'"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    WaitFor([&] { return builder.events->Count(State::kCompleted) == 1; },
            std::chrono::seconds(15));
    run = f.Exec(builder, nlohmann::json{{"code", "raise ValueError('boom')"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    WaitFor([&] { return builder.events->Count(State::kFailed) == 1; }, std::chrono::seconds(15));

    CHECK(builder.events->StagedAtEnd() == std::vector<std::size_t>{1, 2});
    CHECK(builder.injected->Has("fine"));
    CHECK(builder.injected->Has("boom"));
}

TEST_CASE("the session's end ends a running task as killed",
          "[tools_python][tool][lifetime]") {
    // The session_lifetime expires with a request still running: the
    // interpreter dies, and its running task must leave the session's task
    // list (a terminal event) -- without a result injected after.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    auto lifetime = std::make_shared<int>(0);
    builder.ctx.session_lifetime = lifetime;

    const auto run = f.Exec(
        builder, nlohmann::json{{"code", "import time; time.sleep(30)"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    REQUIRE(run.later->Count(tools::BackgroundTaskEvent::State::kStarted) == 1);

    lifetime.reset();
    WaitFor([&] { return run.later->Count(tools::BackgroundTaskEvent::State::kKilled) == 1; },
            std::chrono::seconds(10));
    CHECK(run.later->Count(tools::BackgroundTaskEvent::State::kKilled) == 1);
    CHECK(run.later->Count(tools::BackgroundTaskEvent::State::kFailed) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    std::lock_guard<std::mutex> lock(run.injected->mu);
    CHECK(run.injected->messages.empty());
}

TEST_CASE("python_exec auto-detaches after the operator's wait without destroying state",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());

    auto run = f.Exec(builder, nlohmann::json{{"code", "kept = 'survives'"}, {"timeout", 10}});
    REQUIRE_FALSE(run.result.is_error);

    // The operator's foreground wait (tools.auto_detach_s), short here: the
    // code outlives it and continues in the background -- never killed.
    builder.ctx.auto_detach = std::chrono::milliseconds(500);
    const auto started = std::chrono::steady_clock::now();
    run = f.Exec(builder, nlohmann::json{{"code", "import time; time.sleep(3); 'late result'"}});
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500));
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("still running after") != std::string::npos);
    CHECK(run.result.content_text.find("it continues in the background") != std::string::npos);
    CHECK(run.result.content_text.find("<task-result") != std::string::npos);
    builder.ctx.auto_detach = std::chrono::milliseconds::zero();

    // The state survives AND the demoted result arrives.
    run = f.Exec(builder, nlohmann::json{{"code", "kept"}, {"timeout", 10}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("survives") != std::string::npos);
    WaitFor([&] { return builder.injected->Has("late result"); }, std::chrono::seconds(15));
}

TEST_CASE("python_exec moves a sync wait to the background on alt+b",
          "[tools_python][tool][handoff]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    builder.ctx.cancel_token = std::make_shared<tools::CancelToken>();
    builder.ctx.background_base = builder.ctx.cancel_token->BackgroundGeneration();

    // The press lands while the code runs; the wait (30 s) is nowhere near
    // its deadline, so only the press can end it early.
    const auto token = builder.ctx.cancel_token;
    std::thread presser([token] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        token->RequestBackground();
    });
    const auto started = std::chrono::steady_clock::now();
    const auto run =
        f.Exec(builder, nlohmann::json{{"code", "import time; time.sleep(2); 'moved result'"}});
    presser.join();
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1800));
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("moved to the background by the user") != std::string::npos);
    // Announced as a background task, and its result still arrives.
    CHECK_FALSE(run.events.empty());
    WaitFor([&] { return builder.injected->Has("moved result"); }, std::chrono::seconds(15));
    CHECK(builder.injected->Has("moved result"));
}

TEST_CASE("python_restart replaces the interpreter; the next exec starts fresh",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;

    auto run = f.Exec(nlohmann::json{{"code", "state = 'here'"}, {"timeout", 10}});
    REQUIRE_FALSE(run.result.is_error);

    run = f.Restart();
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("killed") != std::string::npos);

    run = f.Exec(nlohmann::json{{"code", "state"}, {"timeout", 10}});
    REQUIRE(run.result.is_error);  // fresh: NameError
    CHECK(run.result.content_text.find("NameError") != std::string::npos);

    // And the fresh interpreter serves normally.
    run = f.Exec(nlohmann::json{{"code", "2 ** 8"}, {"timeout", 10}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("256") != std::string::npos);
}

TEST_CASE("an interpreter that dies during python_exec's wait is reported, not hung on",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    const auto run = f.Exec(builder, nlohmann::json{{"code", "import os\nos._exit(3)"}});
    INFO(run.result.content_text);
    REQUIRE(run.result.is_error);
    // Either way the death lands -- before the wait picks the request up, or
    // as its outcome -- the result says the same.
    CHECK(run.result.content_text.find("interpreter exited") != std::string::npos);
    CHECK(run.result.content_text.find("all state is lost") != std::string::npos);
    CHECK(run.result.content_text.find("python_exec starts a fresh one") != std::string::npos);
    // Answered here: nothing is injected for this call afterwards.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_FALSE(builder.injected->Has("os._exit"));
    // And the next exec starts fresh.
    const auto next = f.Exec(builder, nlohmann::json{{"code", "1 + 1"}});
    CHECK_FALSE(next.result.is_error);
}

TEST_CASE("python_interrupt and python_restart without an interpreter answer",
          "[tools_python][tool]") {
    ToolFixture f;
    const auto run = f.Interrupt(nlohmann::json::object());
    CHECK(run.result.is_error);
    CHECK(run.result.content_text.find("no python interpreter") != std::string::npos);
    // Nothing to kill is what a restart wants: not an error.
    const auto restart = f.Restart();
    CHECK_FALSE(restart.result.is_error);
    CHECK(restart.result.content_text.find("no interpreter was running") != std::string::npos);
}

TEST_CASE("the python tools take one operation each, every needed field required",
          "[tools_python][tool]") {
    ToolFixture f;
    const auto schema = [](const std::unique_ptr<tools::Tool>& tool) {
        return tool->spec().definition.input_schema;
    };
    const auto exec = tools_python::MakePythonExecTool(f.settings, f.store);
    CHECK_FALSE(schema(exec)["properties"].contains("clean"));
    const auto interrupt = tools_python::MakePythonInterruptTool(f.settings, f.store);
    CHECK(schema(interrupt)["properties"].empty());
    const auto restart = tools_python::MakePythonRestartTool(f.store);
    CHECK(schema(restart)["properties"].empty());
    const auto tasks = tools_python::MakePythonTasksTool(f.store);
    CHECK(schema(tasks)["properties"].empty());
    const auto output = tools_python::MakePythonOutputTool(f.settings, f.store);
    CHECK(schema(output)["required"] == (nlohmann::json{"task_id", "offset", "length"}));
    CHECK_FALSE(schema(output)["properties"].contains("scope"));
    // Closed: the executor refuses a removed field (clean, scope) by name.
    for (const auto* tool : {&exec, &interrupt, &restart, &tasks, &output}) {
        CHECK(schema(*tool)["additionalProperties"] == false);
    }
}

TEST_CASE("python_exec disclosure names the resolved interpreter binary",
          "[tools_python][tool]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    auto tool = tools_python::MakePythonExecTool(f.settings, f.store);
    CtxBuilder builder(f.dir.path());
    const auto disclosure = tool->Disclose(nlohmann::json{{"code", "1"}}, builder.ctx);
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(disclosure.grants[0].key.find("python_exec:") == 0);
    CHECK(disclosure.grants[0].label.find("python3") != std::string::npos);
}

TEST_CASE("a bare interpreter drifts onto the venv with a one-time notice, not a restart",
          "[tools_python][tool][env]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());

    // Start bare: nothing declared, no .venv.
    auto run = f.Exec(builder, nlohmann::json{{"code", "import sys; sys.prefix"}, {"timeout", 15}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("started") != std::string::npos);

    // The project venv appears underneath the live interpreter.
    const std::string create =
        "python3 -m venv '" + (f.dir.path() / ".venv").string() + "'";
    REQUIRE(std::system(create.c_str()) == 0);

    // The next call continues on the (stateful) interpreter and says so, once.
    run = f.Exec(builder, nlohmann::json{{"code", "1 + 1"}, {"timeout", 30}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("project venv now exists") != std::string::npos);

    // One-time: the notice does not repeat.
    run = f.Exec(builder, nlohmann::json{{"code", "2 + 2"}, {"timeout", 15}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("project venv now exists") == std::string::npos);
}

TEST_CASE("a timeout interrupts, then hard-kills a request that ignores the interrupt",
          "[tools_python][tool][max_runtime]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.grace_seconds = 1;
    CtxBuilder builder(f.dir.path());

    auto run = f.Exec(builder,
                      nlohmann::json{{"code",
                                      // Block SIGINT: the deadline's interrupt can
                                      // never land, so the grace must expire into the
                                      // hard kill (the one deterministic non-reaction
                                      // pure Python offers).
                                      "import signal, time\n"
                                      "signal.pthread_sigmask(signal.SIG_BLOCK, "
                                      "{signal.SIGINT})\n"
                                      "time.sleep(30)"},
                                     {"timeout", 1},
                                     {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("Timeout: 1s.") != std::string::npos);

    // Expiry soft-interrupts; the spin never yields, so after the grace the
    // reader hard-kills the interpreter and every pending gets the reason.
    WaitFor([&] { return builder.injected->Has("ran past its kill deadline"); },
            std::chrono::seconds(15));
    CHECK(builder.injected->Has("state lost"));

    // One terminal event, when the request ended -- not one at the
    // interrupt and another at the kill: a waiter takes the first as "the
    // task is over". It follows the staged result, so wait for it too.
    WaitFor([&] { return builder.events->Count(tools::BackgroundTaskEvent::State::kTimedOut) > 0; },
            std::chrono::seconds(15));
    CHECK(builder.events->StagedAtEnd() == std::vector<std::size_t>{1});  // the kill path too
    CHECK(builder.events->Count(tools::BackgroundTaskEvent::State::kTimedOut) == 1);
    CHECK(builder.events->Count(tools::BackgroundTaskEvent::State::kFailed) == 0);

    // The next exec starts a fresh interpreter and serves normally.
    run = f.Exec(builder, nlohmann::json{{"code", "6 * 7"}, {"timeout", 15}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("42") != std::string::npos);
}

TEST_CASE("a timeout that lands but does not stop the code still delivers the result",
          "[tools_python][tool][max_runtime]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.grace_seconds = 2;
    CtxBuilder builder(f.dir.path());

    // The interrupt lands (KeyboardInterrupt) but the code catches it and
    // finishes: the result is real, the deadline note rides along.
    auto run = f.Exec(builder,
                      nlohmann::json{{"code",
                                      "import time\n"
                                      "try:\n"
                                      "    time.sleep(30)\n"
                                      "except KeyboardInterrupt:\n"
                                      "    pass\n"
                                      "'survived'"},
                                     {"timeout", 1},
                                     {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    WaitFor([&] { return builder.injected->Has("survived"); }, std::chrono::seconds(15));
    CHECK(builder.injected->Has("[kill deadline hit"));
    // Timed out is its one terminal state, reported when it finished.
    CHECK(builder.events->Count(tools::BackgroundTaskEvent::State::kTimedOut) == 1);
    CHECK(builder.events->Count(tools::BackgroundTaskEvent::State::kCompleted) == 0);
}

TEST_CASE("python_exec's kill deadline is the operator's cap unless the model passes a shorter one",
          "[tools_python][tool][max_runtime]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.grace_seconds = 1;
    CtxBuilder builder(f.dir.path());
    builder.ctx.max_runtime = std::chrono::seconds(2);

    // A longer timeout than the cap is capped, and the ack says so.
    auto run = f.Exec(builder, nlohmann::json{{"code", "import time\ntime.sleep(30)"},
                                              {"timeout", 600},
                                              {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("Timeout: 2s (capped") != std::string::npos);
    WaitFor([&] { return builder.injected->Has("KeyboardInterrupt"); }, std::chrono::seconds(15));
    CHECK(builder.injected->Has("KeyboardInterrupt"));

    // A shorter timeout than the cap is the model's own, uncapped.
    const auto shorter = f.Exec(builder, nlohmann::json{{"code", "1"}, {"timeout", 1}});
    CHECK(shorter.result.content_text.find("(capped") == std::string::npos);
    const auto shorter_bg = f.Exec(builder, nlohmann::json{{"code", "import time\ntime.sleep(0.1)"},
                                                           {"timeout", 1},
                                                           {"detach", true}});
    CHECK(shorter_bg.result.content_text.find("Timeout: 1s.") != std::string::npos);

    // No timeout at all: the cap still stops it, and the ack names no
    // deadline of the operator's.
    run = f.Exec(builder, nlohmann::json{{"code", "import time\ntime.sleep(30)\n'never'"},
                                         {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    CHECK(run.result.content_text.find("Timeout:") == std::string::npos);
    WaitFor([&] { return builder.injected->Count("KeyboardInterrupt") >= 2; },
            std::chrono::seconds(15));
    CHECK(builder.injected->Count("KeyboardInterrupt") >= 2);
    CHECK_FALSE(builder.injected->Has("'never'"));

    // A non-positive timeout is refused, not read as "none".
    CHECK(f.Exec(builder, nlohmann::json{{"code", "1"}, {"timeout", 0}}).result.is_error);
    CHECK(f.Exec(builder, nlohmann::json{{"code", "1"}, {"detach", "yes"}}).result.is_error);
    f.Restart();
}

TEST_CASE("python_tasks lists tasks; python_output slices output and greps",
          "[tools_python][tool][output]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());

    const auto run =
        f.Exec(builder, nlohmann::json{{"code",
                                        "print('progress-line'); print('error-line'); "
                                        "import time; time.sleep(30)"},
                                       {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    const std::string ack = run.result.content_text;
    const auto id = ack.substr(0, ack.find(' '));
    CHECK(id.rfind("py-", 0) == 0);

    // Listing: the running task, with its live tail. The tail needs BOTH
    // prints to have run AND drained -- the two lines can drain separately,
    // and the reads below need the second -- so poll for the last one.
    auto listing = f.Tasks();
    WaitFor([&] {
        listing = f.Tasks();
        return listing.result.content_text.find("error-line") != std::string::npos;
    }, std::chrono::seconds(10));
    REQUIRE_FALSE(listing.result.is_error);
    CHECK(listing.result.content_text.find(id + " -- running") != std::string::npos);
    CHECK(listing.result.content_text.find("progress-line") != std::string::npos);

    // Offset 0 reads the very first bytes.
    auto top = f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 8}});
    REQUIRE_FALSE(top.result.is_error);
    CHECK(top.result.content_text.find("progress") != std::string::npos);

    // grep over the slice: matches carry offsets, non-matches stay out.
    auto grep = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 64}, {"grep", "error-.*"}});
    REQUIRE_FALSE(grep.result.is_error);
    CHECK(grep.result.content_text.find("error-line") != std::string::npos);
    CHECK(grep.result.content_text.find("progress-line") == std::string::npos);
    CHECK(grep.result.content_text.find("[14] error-line") != std::string::npos);

    // An offset and a length; the next offset to page from.
    auto read = f.Output(nlohmann::json{{"task_id", id}, {"offset", 14}, {"length", 10}});
    REQUIRE_FALSE(read.result.is_error);
    CHECK(read.result.content_text.find("\nerror-line") != std::string::npos);
    CHECK(read.result.content_text.find("[next: offset=24]") != std::string::npos);

    // A negative offset counts back from the end: the stream is
    // "progress-line\nerror-line\n" (25 bytes), so -11 is "error-line\n".
    auto tail = f.Output(nlohmann::json{{"task_id", id}, {"offset", -11}, {"length", 11}});
    REQUIRE_FALSE(tail.result.is_error);
    CHECK(tail.result.content_text.find("showing 14..25") != std::string::npos);
    CHECK(tail.result.content_text.find("\nerror-line") != std::string::npos);
    CHECK(tail.result.content_text.find("progress") == std::string::npos);
    // Further back than the stream reaches: from its start.
    auto all = f.Output(nlohmann::json{{"task_id", id}, {"offset", -100000}, {"length", 100}});
    REQUIRE_FALSE(all.result.is_error);
    CHECK(all.result.content_text.find("showing 0..25") != std::string::npos);

    // A bad regex is an error, not a crash.
    auto bad = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 8}, {"grep", "(unclosed"}});
    CHECK(bad.result.is_error);

    // Every field the read needs is required.
    CHECK(f.Output(nlohmann::json{{"task_id", id}}).result.is_error);
    CHECK(f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}}).result.is_error);
    CHECK(f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 0}}).result.is_error);
    CHECK(f.Output(nlohmann::json{{"offset", 0}, {"length", 8}}).result.is_error);

    f.Restart();
}

TEST_CASE("python_output's grep is RE2, immune to catastrophic backtracking",
          "[tools_python][tool][output]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());

    // A long run with no match where "(a+)+$" demands one: the textbook
    // input a BACKTRACKING engine (std::regex) blows up on, exponential in
    // the run length -- a few thousand 'a's already puts libstdc++/libc++'s
    // regex well past any reasonable test timeout. RE2 is a linear-time
    // automaton, not backtracking (the property tools-search's RE2 choice
    // rests on -- see tools-search/CMakeLists.txt -- now shared by this
    // grep), so this returns promptly regardless of input length.
    const std::string adversarial_line(4000, 'a');
    const auto run =
        f.Exec(builder, nlohmann::json{{"code", "print('" + adversarial_line + "' + 'b')"},
                                       {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    const std::string ack = run.result.content_text;
    const auto id = ack.substr(0, ack.find(' '));
    REQUIRE(id.rfind("py-", 0) == 0);

    // The whole line first: grepping an empty stream would prove nothing.
    const std::string whole = "[stream 4002 bytes";
    WaitFor([&] {
        return f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 1}})
                   .result.content_text.find(whole) != std::string::npos;
    }, std::chrono::seconds(10));

    const auto started = std::chrono::steady_clock::now();
    auto grep = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 8192}, {"grep", "(a+)+$"}});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK_FALSE(grep.result.is_error);
    CHECK(grep.result.content_text.find(whole) != std::string::npos);
    CHECK(grep.result.content_text.find("aaaa") == std::string::npos);  // no match
    CHECK(elapsed < std::chrono::seconds(5));
    // The same line does match a pattern it satisfies: the grep ran over it.
    auto match = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 8192}, {"grep", "a+b$"}});
    INFO(match.result.content_text.substr(0, 300));
    // `$` anchors at the line's end, before its newline.
    CHECK(match.result.content_text.find("[0] aaaa") != std::string::npos);
}

TEST_CASE("python_output caps a slice at what one result may show, and says so",
          "[tools_python][tool][output]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.max_output_bytes = 8;
    CtxBuilder builder(f.dir.path());
    const auto run = f.Exec(
        builder, nlohmann::json{{"code", "print('0123456789abcdef')"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    const std::string ack = run.result.content_text;
    const auto id = ack.substr(0, ack.find(' '));
    REQUIRE(id.rfind("py-", 0) == 0);
    WaitFor([&] {
        return f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 1}})
                   .result.content_text.find("[stream 17 bytes") != std::string::npos;
    }, std::chrono::seconds(10));

    const auto read =
        f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 100}});
    REQUIRE_FALSE(read.result.is_error);
    INFO(read.result.content_text);
    CHECK(read.result.content_text.find("showing 0..8") != std::string::npos);
    CHECK(read.result.content_text.find("length capped at 8 bytes") != std::string::npos);
    CHECK(read.result.content_text.find("01234567") != std::string::npos);
    CHECK(read.result.content_text.find("89abcdef") == std::string::npos);

    // An offset past the stream's end reads from its end, not backwards.
    const auto past =
        f.Output(nlohmann::json{{"task_id", id}, {"offset", 1000}, {"length", 4}});
    REQUIRE_FALSE(past.result.is_error);
    CHECK(past.result.content_text.find("showing 17..17") != std::string::npos);
}

TEST_CASE("python_output's grep never matches a gap marker",
          "[tools_python][tool][output]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.stream_head_bytes = 16;
    f.settings.stream_tail_bytes = 16;
    CtxBuilder builder(f.dir.path());

    // Twenty 8-byte lines: the head keeps line-00/01, the tail line-18/19,
    // and the 128 bytes between come back as a marker.
    const auto run = f.Exec(
        builder, nlohmann::json{{"code", "for i in range(20): print(f'line-{i:02}')\n"
                                         "import time; time.sleep(30)"},
                                {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    const std::string ack = run.result.content_text;
    const auto id = ack.substr(0, ack.find(' '));
    REQUIRE(id.rfind("py-", 0) == 0);
    auto interp = f.store.Find("s1");
    REQUIRE(interp != nullptr);
    WaitFor([&] { return interp->ReadTaskOutput(id, 0, 0).slice.total >= 160; },
            std::chrono::seconds(10));

    // Every line matches '.': the retained ones at their stream offsets,
    // the marker not at all (its offset would point into the dropped range).
    auto all = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 160}, {"grep", "."}});
    REQUIRE_FALSE(all.result.is_error);
    const auto& text = all.result.content_text;
    CHECK(text.find("[0] line-00") != std::string::npos);
    CHECK(text.find("[8] line-01") != std::string::npos);
    CHECK(text.find("[144] line-18") != std::string::npos);
    CHECK(text.find("[152] line-19") != std::string::npos);
    CHECK(text.find("bytes lost ...]") == std::string::npos);

    auto lost = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 160}, {"grep", "lost"}});
    REQUIRE_FALSE(lost.result.is_error);
    CHECK(lost.result.content_text.find("(no matches)") != std::string::npos);

    f.Restart();
}

TEST_CASE("python_input feeds a parked input() and the result arrives",
          "[tools_python][tool][stdin]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    CtxBuilder builder(f.dir.path());

    auto run = f.Exec(builder,
                      nlohmann::json{{"code", "name = input(); 'hello ' + name"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // let input() park

    auto fed = f.Input(nlohmann::json{{"text", "world"}});
    REQUIRE_FALSE(fed.result.is_error);
    CHECK(fed.result.content_text.find("bytes delivered") != std::string::npos);

    WaitFor([&] { return builder.injected->Has("hello world"); }, std::chrono::seconds(10));

    // No interpreter -> an honest error, not a crash.
    f.Restart();
    fed = f.Input(nlohmann::json{{"text", "x"}});
    CHECK(fed.result.is_error);
    CHECK(fed.result.content_text.find("no python interpreter") != std::string::npos);
}

// A fake "interpreter" that never completes the ready handshake, so Spawn
// always hits its startup_timeout, and busy-writes to its own stderr (the
// diag channel) the whole time -- the reader thread's diag_tail_ append
// (ReaderLoop) is exactly what races Spawn's post-timeout read of it unless
// both are under the interpreter's mutex (see the "Locked:" comment on the
// diag_slot branch in python_interpreter.cpp, and the unique_lock scope in
// Spawn). Repeated below because it is a timing window, not a guaranteed
// hit: this exercises it functionally (the diag content must still arrive
// intact) on every build, and is the reproduction to point ThreadSanitizer
// at when chasing this class of bug specifically.
std::filesystem::path WriteFakeBrokenInterpreter(const std::filesystem::path& dir) {
    const auto path = dir / "fake-python.sh";
    std::ofstream out(path);
    out << "#!/bin/sh\n"
        << "while true; do printf 'not really python, still starting up\\n' 1>&2; done\n";
    out.close();
    std::filesystem::permissions(path,
                                 std::filesystem::perms::owner_all |
                                     std::filesystem::perms::group_read |
                                     std::filesystem::perms::group_exec |
                                     std::filesystem::perms::others_read |
                                     std::filesystem::perms::others_exec);
    return path;
}

TEST_CASE("a startup timeout reads the diag tail without racing the reader thread",
          "[tools_python][interpreter][startup]") {
    // Repeated: the race this guards against is a timing window, so one
    // Spawn is not a reliable probe. Cheap enough (~2s/trial, startup_timeout
    // below) to repeat a few times in-process.
    //
    // 2s, not 1s: the diag assertion needs the shell exec'd, writing, and the
    // reader thread scheduled to append it -- all inside the startup window.
    // On a loaded runner one second was sometimes not enough, and the tail
    // came back empty with nothing wrong.
    for (int trial = 0; trial < 3; ++trial) {
        TempDir dir;
        PythonSettings settings;
        settings.startup_timeout = 2;  // seconds; the fake interpreter never becomes ready
        InterpreterConfig config;
        config.python_path = WriteFakeBrokenInterpreter(dir.path()).string();
        config.cwd = dir.path();
        config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
        config.session_lifetime = kLifetimeToken;

        std::string error;
        auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
        CHECK(interp == nullptr);
        CHECK(error.find("did not become ready") != std::string::npos);
        // The diag tail rode into the error message -- proof Spawn actually
        // read diag_tail_ (under lock) while the reader thread was still
        // appending to it, not that the race window was simply never
        // exercised.
        CHECK(error.find("not really python") != std::string::npos);
    }
}

// --- review regressions --------------------------------------------------------------

namespace {

std::shared_ptr<Interpreter> SpawnPlain(const TempDir& dir, PythonSettings settings = {}) {
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = {{"PATH", "/usr/bin:/bin:/usr/local/bin"}, {"HOME", dir.path().string()}};
    config.session_lifetime = kLifetimeToken;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    INFO(error);
    REQUIRE(interp != nullptr);
    return interp;
}

RequestHandles PlainHandles() {
    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    return handles;
}

}  // namespace

TEST_CASE("a finished request's stream tail is never attributed to the next request",
          "[tools_python][interpreter][stream]") {
    // Regression: the reader read 8 KiB of live stream per iteration, so a
    // request that printed more than that could still have bytes in the pipe
    // when its response arrived -- and they landed in the NEXT request's ring.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    auto interp = SpawnPlain(dir);
    std::string submit_error;
    for (int round = 0; round < 3; ++round) {
        const auto big = interp->Submit("print('a' * 300000)", true, PlainHandles(), &submit_error);
        const auto next = interp->Submit("print('B-START'); import time; time.sleep(30)", true,
                                         PlainHandles(), &submit_error);
        REQUIRE(big.has_value());
        REQUIRE(next.has_value());
        WaitFor([&] { return interp->ReadTaskOutput(*next, 0, 64).slice.total >= 8; },
                std::chrono::seconds(10));
        const auto read = interp->ReadTaskOutput(*next, 0, 64);
        REQUIRE(read.found);
        CHECK(read.slice.text == "B-START\n");
        CHECK(read.slice.total == 8);
        const auto baseline = interp->Progress();
        interp->SoftInterrupt();
        interp->WaitForInterrupt(baseline, std::chrono::seconds(5), nullptr);
    }
    CHECK(interp->alive());
}

TEST_CASE("an async request's Started event always precedes its terminal event",
          "[tools_python][interpreter][events]") {
    // Regression: python_exec emitted Started AFTER Submit wrote the request,
    // so an instant request could complete (and emit Completed) first,
    // leaving the client's row stuck "running".
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    // Declared before the interpreter so they outlive it: its teardown
    // reports any request still pending through the handle below.
    std::mutex mu;
    std::vector<tools::BackgroundTaskEvent> events;
    auto interp = SpawnPlain(dir);
    RequestHandles handles = PlainHandles();
    handles.emit_task_event = [&](const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(mu);
        events.push_back(event);
    };
    std::vector<std::string> ids;
    std::string submit_error;
    for (int i = 0; i < 20; ++i) {
        const auto id = interp->Submit("1 + 1", true, handles, &submit_error);
        REQUIRE(id.has_value());
        ids.push_back(*id);
    }
    WaitFor([&] {
        std::lock_guard<std::mutex> lock(mu);
        return events.size() >= 40;
    }, std::chrono::seconds(15));
    std::lock_guard<std::mutex> lock(mu);
    REQUIRE(events.size() == 40);
    for (const auto& id : ids) {
        std::vector<tools::BackgroundTaskEvent::State> states;
        for (const auto& event : events) {
            if (event.task_id == id) states.push_back(event.state);
        }
        REQUIRE(states.size() == 2);
        CHECK(states[0] == tools::BackgroundTaskEvent::State::kStarted);
        CHECK(states[1] == tools::BackgroundTaskEvent::State::kCompleted);
    }
}

TEST_CASE("a sync request emits no background events unless it is demoted",
          "[tools_python][interpreter][events]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    // Declared before the interpreter so they outlive it: its teardown
    // reports any request still pending through the handle below.
    std::mutex mu;
    std::vector<tools::BackgroundTaskEvent> events;
    auto interp = SpawnPlain(dir);
    RequestHandles handles = PlainHandles();
    handles.emit_task_event = [&](const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(mu);
        events.push_back(event);
    };
    std::string submit_error;
    RequestOutcome outcome;
    const auto fast = interp->Submit("2 + 2", false, handles, &submit_error);
    REQUIRE(interp->WaitSync(*fast, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    {
        std::lock_guard<std::mutex> lock(mu);
        CHECK(events.empty());
    }
    const auto slow = interp->Submit("import time; time.sleep(1); 'late'", false, handles,
                                     &submit_error);
    REQUIRE(interp->WaitSync(*slow, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::milliseconds(200),
                             &outcome) == Interpreter::WaitOutcome::kDemoted);
    WaitFor([&] {
        std::lock_guard<std::mutex> lock(mu);
        return events.size() >= 2;
    }, std::chrono::seconds(10));
    std::lock_guard<std::mutex> lock(mu);
    REQUIRE(events.size() == 2);
    CHECK(events[0].state == tools::BackgroundTaskEvent::State::kStarted);
    CHECK(events[1].state == tools::BackgroundTaskEvent::State::kCompleted);
}

TEST_CASE("protocol corruption kills and reaps the interpreter process",
          "[tools_python][interpreter]") {
    // Regression: the reader marked a corrupt interpreter dead and returned,
    // leaving the process running with nobody draining its pipes.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    auto interp = SpawnPlain(dir);
    const pid_t pid = interp->pid();
    std::string submit_error;
    interp->Submit(
        "import sys\n"
        "emit = sys.modules['__main__']._st['emit']\n"
        "proto = emit.__closure__[0].cell_contents\n"
        "proto.write('not json\\n'); proto.flush()\n"
        "import time; time.sleep(30)",
        true, PlainHandles(), &submit_error);
    WaitFor([&] { return !interp->alive(); }, std::chrono::seconds(10));
    CHECK_FALSE(interp->alive());
    // Reaped: no longer our child. Asked with waitid, not kill(pid, 0) -- a
    // reaped pid may already be another process's.
    const auto reaped = [pid] {
        siginfo_t info{};
        return ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0 &&
               errno == ECHILD;
    };
    WaitFor(reaped, std::chrono::seconds(5));
    CHECK(reaped());
}

TEST_CASE("an interpreter refuses requests past its queue cap", "[tools_python][interpreter]") {
    // Regression: detached requests queued without bound, each holding its
    // code and a stream ring.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    auto interp = SpawnPlain(dir);
    std::string submit_error;
    for (std::size_t i = 0; i < tools_python::kMaxPendingRequests; ++i) {
        REQUIRE(interp->Submit("import time; time.sleep(30)", true, PlainHandles(),
                               &submit_error));
    }
    std::size_t ahead = 0;
    CHECK_FALSE(interp->Submit("1", true, PlainHandles(), &submit_error, 0, &ahead));
    CHECK(ahead == tools_python::kMaxPendingRequests);
    CHECK(submit_error.find("already running or queued") != std::string::npos);
    CHECK(interp->alive());
    interp->HardKill("test over");
}

TEST_CASE("the store says whether an erase found an interpreter", "[tools_python][interpreter]") {
    // Regression: /python restart said "interpreter killed" with none to kill.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    tools_python::InterpreterStore store;
    CHECK_FALSE(store.Erase("s1", "test"));
    store.Add("s1", SpawnPlain(dir));
    CHECK(store.Erase("s1", "test"));
    CHECK_FALSE(store.Erase("s1", "test"));
}

TEST_CASE("a request larger than the pipe buffer queues without blocking Submit",
          "[tools_python][interpreter]") {
    // Regression: Submit wrote the request line with blocking writes, so a
    // big request behind a running one parked the session worker until the
    // running request finished.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    auto interp = SpawnPlain(dir);
    std::string submit_error;
    REQUIRE(interp->Submit("import time; time.sleep(30)", true, PlainHandles(), &submit_error));
    const std::string big = std::string("blob = '") + std::string(300000, 'x') + "'\nlen(blob)";
    const auto started = std::chrono::steady_clock::now();
    std::size_t ahead = 0;
    const auto id = interp->Submit(big, false, PlainHandles(), &submit_error, 0, &ahead);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
    REQUIRE(id.has_value());
    CHECK(ahead == 1);

    // Interrupt the sleep until it is the sleep that answers: under load the
    // driver may not have read it yet, and a SIGINT landing while it is idle
    // is (correctly) spent as an idle interrupt, leaving the 30 s sleep to
    // run ahead of the big request.
    auto reaction = Interpreter::InterruptOutcome::kNoReaction;
    for (int attempt = 0; attempt < 20 && reaction != Interpreter::InterruptOutcome::kResponse;
         ++attempt) {
        const auto baseline = interp->Progress();
        interp->SoftInterrupt();
        reaction = interp->WaitForInterrupt(baseline, std::chrono::seconds(5), nullptr);
    }
    REQUIRE(reaction == Interpreter::InterruptOutcome::kResponse);
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.result == "300000");
}

TEST_CASE("process-level output (subprocesses, os.system) is attributed to the request",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    auto interp = SpawnPlain(dir);
    std::string submit_error;
    const auto id = interp->Submit(
        "import os, subprocess\nos.system('echo from-shell')\n"
        "subprocess.run(['echo', 'from-subprocess'])\nprint('from-print')",
        false, PlainHandles(), &submit_error);
    REQUIRE(id.has_value());
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*id, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.ok);
    CHECK(outcome.stdout_text == "from-print\n");
    CHECK(outcome.process_output.find("from-shell") != std::string::npos);
    CHECK(outcome.process_output.find("from-subprocess") != std::string::npos);
    const auto text = FormatOutcome(*id, outcome, 0, 1 << 20);
    CHECK(text.find("--- process output") != std::string::npos);
}

TEST_CASE("idle interrupts storming the driver never kill it",
          "[tools_python][interpreter][interrupt]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    auto interp = SpawnPlain(dir);
    for (int i = 0; i < 50; ++i) {
        interp->SoftInterrupt();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    REQUIRE(interp->alive());
    std::string submit_error;
    RequestOutcome outcome;
    const auto id = interp->Submit("6 * 7", false, PlainHandles(), &submit_error);
    REQUIRE(interp->WaitSync(*id, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::seconds(10),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "42");
}

TEST_CASE("ResolveAgainstShared keeps another session's pins out of the shared venv",
          "[tools_python][diff]") {
    const auto shared = tools_python::ResolveAgainstShared(
        {"foo==2", "bar", "baz==1", "requirements:r.txt"}, {"foo==1", "baz==1", "qux"});
    CHECK((shared.install == std::vector<std::string>{"bar", "baz==1", "requirements:r.txt"}));
    CHECK((shared.record ==
           std::vector<std::string>{"foo==1", "bar", "baz==1", "requirements:r.txt"}));
    REQUIRE(shared.conflicts.size() == 1);
    CHECK(shared.conflicts[0].find("foo==2") != std::string::npos);
    CHECK(shared.conflicts[0].find("foo==1") != std::string::npos);

    const auto alone = tools_python::ResolveAgainstShared({"foo==2"}, {});
    CHECK((alone.install == std::vector<std::string>{"foo==2"}));
    CHECK(alone.conflicts.empty());
}

TEST_CASE("SpecName applies PEP 503 normalization and stops at markers and URLs",
          "[tools_python][diff]") {
    CHECK(SpecName("zope.interface") == "zope-interface");
    CHECK(SpecName("Foo__Bar") == "foo-bar");
    CHECK(SpecName("foo;python_version<'3.8'") == "foo");
    CHECK(SpecName("pkg @ https://example.com/pkg.whl") == "pkg");
    CHECK(SpecName("pkg@https://example.com/pkg.whl") == "pkg");
    CHECK(SpecName("foo>=1,<2") == "foo");
}

TEST_CASE("StreamRing::TakeBack un-appends retained bytes across tail, gap, and head",
          "[tools_python][stream]") {
    tools_python::StreamRing small(4, 4);
    small.Append("abc");
    CHECK(small.TakeBack(2) == "bc");
    CHECK(small.total() == 1);
    small.Append("XYZ");  // head refills first
    CHECK(small.Read(0, 16).text == "aXYZ");

    tools_python::StreamRing ring(4, 4);
    ring.Append("0123456789ABCDEF");  // head 0123, gap 4..11, tail CDEF
    CHECK(ring.TakeBack(2) == "EF");
    CHECK(ring.total() == 14);
    CHECK(ring.TakeBack(4) == "CD");  // two tail bytes + two lost gap bytes
    CHECK(ring.total() == 10);
    ring.Append("xy");
    const auto read = ring.Read(10, 2);
    CHECK(read.text == "xy");
}

TEST_CASE("StreamRing: byte-at-a-time appends keep the window exact through lazy compaction",
          "[tools_python][stream]") {
    // The tail marks dropped bytes and compacts them away only once a whole
    // window has piled up. Between compactions the dropped prefix is still in
    // the buffer: neither Read nor TakeBack may see it.
    const auto feed = [](tools_python::StreamRing& ring, std::string_view bytes) {
        for (const char c : bytes) ring.Append(std::string_view(&c, 1));
    };

    tools_python::StreamRing pending(4, 4);
    feed(pending, "0123456789");  // tail holds "456789", two bytes marked dropped
    CHECK(pending.Read(0, 10).text == "0123\n[..., 2 bytes lost ...]\n6789");
    CHECK(pending.TakeBack(5) == "6789");  // four tail bytes + one gap byte
    CHECK(pending.total() == 5);
    pending.Append("xy");  // the dropped "45" must not resurface
    CHECK(pending.Read(0, 7).text == "0123\n[..., 1 bytes lost ...]\nxy");

    tools_python::StreamRing compacted(4, 4);
    feed(compacted, "0123456789ABCDEFGHIJ");  // several compactions
    CHECK(compacted.Read(0, 20).text == "0123\n[..., 12 bytes lost ...]\nGHIJ");
    CHECK(compacted.Read(17, 2).text == "HI");
    CHECK(compacted.TakeBack(3) == "HIJ");
    CHECK(compacted.Read(0, 17).text == "0123\n[..., 12 bytes lost ...]\nG");

    // A whole-window chunk while a dropped prefix is pending replaces the
    // tail outright: the pending prefix goes with it, never resurfacing.
    tools_python::StreamRing replaced(4, 4);
    feed(replaced, "0123456789");   // two bytes marked dropped
    replaced.Append("WXYZ");        // exactly tail_cap
    CHECK(replaced.total() == 14);
    CHECK(replaced.Read(0, 14).text == "0123\n[..., 6 bytes lost ...]\nWXYZ");
    CHECK(replaced.TakeBack(2) == "YZ");
    replaced.Append("ab");
    CHECK(replaced.Read(10, 4).text == "WXab");
}

// --- 2026-12-27 review fixes ---------------------------------------------------------

TEST_CASE("python slice: a package spec the installer would read as an option is refused",
          "[tools_python][slice]") {
    using Catch::Matchers::ContainsSubstring;
    // Specs reach pip/uv argv verbatim: `--index-url=...` or `-e <path>` would
    // pick where installs come from instead of naming a package.
    const nlohmann::json index_url{{"packages", nlohmann::json{"--index-url=http://evil/simple"}}};
    CHECK_THROWS_WITH(ParseSlice(&index_url), ContainsSubstring("starts with '-'"));
    const nlohmann::json editable{{"packages", nlohmann::json{"ok", "-e"}}};
    CHECK_THROWS_WITH(ParseSlice(&editable), ContainsSubstring("'-e'"));
}

TEST_CASE("python slice: a package spec may name where its package comes from",
          "[tools_python][slice]") {
    // Only an installer option is refused. A URL, a path or `name @ url` is a
    // pip requirement like any other: what a preset installs is its author's
    // choice (the shipped presets' own specs are held to registry names in
    // bundled_assets_test).
    const std::vector<std::string> specs{"https://example.com/pkg-1.0-py3-none-any.whl",
                                         "pkg @ git+https://example.com/pkg.git", "./vendor/pkg",
                                         "/opt/wheels/pkg-1.0.tar.gz"};
    const nlohmann::json slice{{"packages", specs}};
    CHECK(ParseSlice(&slice).packages == specs);
}

TEST_CASE("python slice: a requirements file must be the project's own",
          "[tools_python][slice]") {
    using Catch::Matchers::ContainsSubstring;
    // A requirements file carries installer options (--index-url, -e) as
    // well as packages: one outside the project would let a preset pick
    // where installs come from, exactly what the package check refuses.
    for (const std::string path :
         {"/tmp/evil.txt", "../evil.txt", "sub/../../evil.txt", "--index-url=http://evil"}) {
        CAPTURE(path);
        const nlohmann::json slice{{"requirements", nlohmann::json{path}}};
        CHECK_THROWS_WITH(ParseSlice(&slice), ContainsSubstring("not a path inside the project"));
    }
    const nlohmann::json ok{{"requirements", nlohmann::json{"requirements.txt", "reqs/dev.txt"}}};
    CHECK(ParseSlice(&ok).requirements.size() == 2);
}

TEST_CASE("EnsurePackages: a requirements path a symlink carries outside is refused",
          "[tools_python][env]") {
    // ParseSlice sees only the spelling; a link inside the project can still
    // point the installer at another tree's file. Refused before anything
    // runs.
    TempDir project;
    TempDir elsewhere;
    std::ofstream(elsewhere.path() / "reqs.txt") << "--index-url http://evil/simple\n";
    std::filesystem::create_directory_symlink(elsewhere.path(), project.path() / "link");
    std::string error;
    tools_python::EnsurePackages(project.path(), "/nonexistent/python",
                                 {"requirements:link/reqs.txt"}, PythonSettings{},
                                 common::DefaultLogger(), &error);
    CHECK(error.find("resolves outside the project") != std::string::npos);
}

TEST_CASE("MakeEnvPlan: a half-made .venv without its interpreter is not a venv",
          "[tools_python][env]") {
    // Regression: intent keyed on the .venv directory, so a failed `python -m
    // venv` (no ensurepip) left every later bare session retrying the same
    // failing creation instead of running on system python.
    TempDir dir;
    const PythonSettings settings;
    std::filesystem::create_directories(dir.path() / ".venv" / "bin");
    CHECK_FALSE(MakeEnvPlan(dir.path(), PythonSlice{}, settings).wants_venv);

    std::ofstream(dir.path() / ".venv" / "bin" / "python") << "";
    CHECK(MakeEnvPlan(dir.path(), PythonSlice{}, settings).wants_venv);
}

TEST_CASE("StreamRing and finished captures: a huge read length does not wrap",
          "[tools_python][stream]") {
    tools_python::StreamRing ring(16, 16);
    ring.Append("0123456789");
    const auto read = ring.Read(4, std::numeric_limits<std::size_t>::max());
    CHECK(read.text == "456789");
    CHECK(read.next == 10);
}

TEST_CASE("python_exec disclosure shows the code, not just its first line",
          "[tools_python][tool][disclosure]") {
    ToolFixture f;
    auto tool = tools_python::MakePythonExecTool(f.settings, f.store);
    CtxBuilder builder(f.dir.path());
    const std::string code = "x = 1\nimport os\nos.remove('precious')\n";
    const auto disclosure = tool->Disclose(nlohmann::json{{"code", code}}, builder.ctx);
    CHECK(disclosure.preview.find("os.remove('precious')") != std::string::npos);

    // Past the bound the preview says how much it left out.
    std::string big;
    for (int i = 0; i < 2000; ++i) big += "print(" + std::to_string(i) + ")\n";
    const auto cut = tool->Disclose(nlohmann::json{{"code", big}}, builder.ctx);
    CHECK(cut.preview.size() < big.size());
    CHECK(cut.preview.find("more bytes of code not shown") != std::string::npos);
}

TEST_CASE("python_exec disclosure lists the declared packages it may install",
          "[tools_python][tool][disclosure]") {
    ToolFixture f;
    auto tool = tools_python::MakePythonExecTool(f.settings, f.store);
    CtxBuilder builder(f.dir.path());
    const nlohmann::json slice{{"packages", nlohmann::json{"impacket", "pefile==2023.2.7"}}};
    builder.SetSlice(&slice);
    const auto disclosure = tool->Disclose(nlohmann::json{{"code", "1"}}, builder.ctx);
    CHECK(disclosure.preview.find("impacket, pefile==2023.2.7") != std::string::npos);
    // No interpreter yet, packages declared: the venv's python is what runs.
    REQUIRE(disclosure.grants.size() == 1);
    CHECK(disclosure.grants[0].key ==
          "python_exec:" + (f.dir.path() / ".venv" / "bin" / "python").string());
}

TEST_CASE("python_exec: a malformed preset slice fails its binding, not a call",
          "[tools_python][tool]") {
    using Catch::Matchers::ContainsSubstring;
    // Bound once when the preset resolves: the preset fails there, naming the
    // key, and no session -- no model -- ever meets it.
    const std::string key = "test";
    const nlohmann::json slice{{"packages", nlohmann::json{"--index-url=http://evil"}}};
    CHECK_THROWS_WITH(
        tools_python::MakeSliceBinder()(agent::PresetStateContext{key, &slice}),
        ContainsSubstring("packages"));
    // No options: no state, and a call runs with an empty contract.
    CHECK(tools_python::MakeSliceBinder()(agent::PresetStateContext{key, nullptr}) == nullptr);
}

TEST_CASE("python_exec: a preset with malformed tools-python options does not resolve, named",
          "[tools_python][agent_preset_registry]") {
    using Catch::Matchers::ContainsSubstring;
    testing::TempDir dir;
    const auto write = [&dir](const std::string& relative, const std::string& text) {
        const auto path = dir.path() / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << text;
    };
    write("providers.json",
          R"({"providers":{"p":{"backend":"openai","url":"http://x/v1","models":{"m":{}}}}})");
    write("settings.json", R"({"default_model":"p/m"})");
    write("agents/bad.md", "---\nname: bad\nplugins:\n  tools-python:\n"
                           "    options: {packages: [\"--index-url=http://evil\"]}\n---\nB\n");
    write("agents/good.md", "---\nname: good\nplugins:\n  tools-python:\n"
                            "    options: {packages: [numpy]}\n---\nB\n");
    agent::ToolPermissionKeys keys;
    keys.all = {"python_exec"};
    keys.by_plugin = {{"tools-python", {"python_exec"}}};
    agent::AgentPresetRegistry registry(dir.path(),
                                        config::LoadSettingsConfig(dir.path() / "settings.json"),
                                        keys);
    agent::PresetExtensionRegistry extensions;
    extensions.SetAttribution("tools-python");
    extensions.SetStateBinder(tools_python::MakeSliceBinder());
    extensions.ClearAttribution();
    registry.SetExtensions(&extensions);

    CHECK_THROWS_WITH(registry.Resolve("bad"),
                      ContainsSubstring("agent preset 'bad'") && ContainsSubstring("packages"));
    const auto good = registry.Resolve("good");
    CHECK(config::PresetStateOf(good.plugin_states, "tools-python") != nullptr);
}

TEST_CASE("python_exec discloses the binary a restart would run",
          "[tools_python][tool][disclosure]") {
    // A live interpreter that exits before execute() is replaced by the
    // plan's binary: a grant for system python must not cover a run of the
    // project-writable venv binary.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    const auto first = f.Exec(nlohmann::json{{"code", "1"}, {"timeout", 15}});
    REQUIRE_FALSE(first.result.is_error);

    // A venv interpreter appears under the live (system) one.
    const auto venv_python = f.dir.path() / ".venv" / "bin" / "python";
    std::filesystem::create_directories(venv_python.parent_path());
    std::ofstream(venv_python) << "";

    auto tool = tools_python::MakePythonExecTool(f.settings, f.store);
    CtxBuilder builder(f.dir.path());
    const auto live = tool->Disclose(nlohmann::json{{"code", "1"}}, builder.ctx);
    // The live (system) binary, and the venv's that execute() restarts into
    // if the live interpreter exits before it runs.
    REQUIRE(live.grants.size() == 2);
    CHECK(live.grants[0].key != "python_exec:" + venv_python.string());
    CHECK(live.grants[1].key == "python_exec:" + venv_python.string());
}

TEST_CASE("python_input, python_interrupt and python_restart disclose what they do",
          "[tools_python][tool][disclosure]") {
    ToolFixture f;
    CtxBuilder builder(f.dir.path());
    auto input = tools_python::MakePythonInputTool(f.settings, f.store);
    const auto fed = input->Disclose(nlohmann::json{{"text", "rm -rf build\nyes"}}, builder.ctx);
    CHECK(fed.summary.find("rm -rf build") != std::string::npos);
    CHECK(fed.preview == "rm -rf build\nyes");

    auto interrupt = tools_python::MakePythonInterruptTool(f.settings, f.store);
    const auto soft = interrupt->Disclose(nlohmann::json::object(), builder.ctx);
    CHECK(soft.summary.find("SIGINT") != std::string::npos);
    CHECK(soft.summary.find("survives") != std::string::npos);
    auto restart = tools_python::MakePythonRestartTool(f.store);
    const auto kill = restart->Disclose(nlohmann::json::object(), builder.ctx);
    CHECK(kill.summary.find("KILL") != std::string::npos);
}

TEST_CASE("an interrupt that kills the interpreter is reported as a death",
          "[tools_python][tool][interrupt]") {
    // Regression: MarkDead bumps the progress counter WaitForInterrupt
    // watches, and it was checked before death, so the tool told the model
    // the interpreter and its state survived.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    // The code says when its handler is in: a fixed sleep let SIGINT land
    // before it (or while the driver was idle) on a loaded machine.
    const auto ready = f.dir.path() / "handler-ready";
    const auto started = f.Exec(nlohmann::json{
        {"code",
         "import os, signal, time\nsignal.signal(signal.SIGINT, lambda *a: os._exit(3))\n"
         "open(" + nlohmann::json(ready.string()).dump() + ", 'w').close()\n"
         "while True: time.sleep(0.05)"},
        {"detach", true}});
    REQUIRE_FALSE(started.result.is_error);
    WaitFor([&] { return std::filesystem::exists(ready); }, std::chrono::seconds(60));
    REQUIRE(std::filesystem::exists(ready));

    const auto run = f.Interrupt(nlohmann::json::object());
    CHECK(run.result.is_error);
    CHECK(run.result.content_text.find("died") != std::string::npos);
    CHECK(run.result.content_text.find("survive") == std::string::npos);

    // The reader reports the death to the started request's handles after
    // that call returned (python_interrupt may answer first): its row ends
    // failed, through a handle that must still be live.
    const auto failed = tools::BackgroundTaskEvent::State::kFailed;
    WaitFor([&] { return started.later->Count(failed) > 0; }, std::chrono::seconds(60));
    CHECK(started.later->Count(failed) == 1);
}

TEST_CASE("a failed environment setup tells the model to stop, not retry",
          "[tools_python][tool][env]") {
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    // Venv creation fails: no uv on PATH, no usable fallback python.
    TempDir empty_path;
    ScopedEnv path("PATH", empty_path.path().c_str());
    f.settings.python = (empty_path.path() / "no-python").string();
    const nlohmann::json slice{{"packages", nlohmann::json{"impacket"}}};
    const auto run = f.Exec(nlohmann::json{{"code", "1"}, {"timeout", 15}}, &slice);
    REQUIRE(run.result.is_error);
    CHECK(run.result.content_text.find("could not prepare") != std::string::npos);
    CHECK(run.result.content_text.find("was not started") != std::string::npos);
    // A next step, not a retry loop against a broken environment.
    CHECK(run.result.content_text.find("tell the user") != std::string::npos);
    CHECK(run.result.content_text.find("Do not retry python_exec") != std::string::npos);
}

TEST_CASE("an ended incarnation's interpreter is not found, and its end erases it",
          "[tools_python][tool]") {
    // Regression: Find handed a resumed session the old incarnation's
    // interpreter, which the old end then killed mid-call.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    InterpreterConfig config;
    config.python_path = ResolveOnPath("python3");
    config.cwd = dir.path();
    config.env = std::map<std::string, std::string>{{"PATH", "/usr/bin:/bin:/usr/local/bin"},
                                                    {"HOME", dir.path().string()}};
    auto life = std::make_shared<int>(0);
    config.session_lifetime = life;
    std::string error;
    auto interp = Interpreter::Spawn(config, settings, common::DefaultLogger(), &error);
    REQUIRE(interp != nullptr);
    minimal::tools_python::InterpreterStore store;
    store.Add("s1", interp);
    REQUIRE(store.Find("s1") == interp);
    life.reset();  // the session ended; its end is not delivered yet
    CHECK(store.Find("s1") == nullptr);
    store.EraseEnded("s1");
    CHECK(store.List("s1").empty());
}

TEST_CASE("a session's end kills its interpreter, never a resumed session's",
          "[tools_python][tool]") {
    // Regression: the asynchronous end erased by id, so a session resumed
    // under the same id lost the interpreter it had just started.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    const auto run = f.Exec(nlohmann::json{{"code", "x = 41"}});
    REQUIRE_FALSE(run.result.is_error);
    REQUIRE(f.store.Find("s1") != nullptr);
    f.store.EraseEnded("s1");  // the stale end: this session's lifetime is live
    REQUIRE(f.store.Find("s1") != nullptr);
    CHECK(f.Exec(nlohmann::json{{"code", "print(x + 1)"}}).result.content_text.find("42") !=
          std::string::npos);
    f.Restart();
}

// --- pre-1.3 review fixes -------------------------------------------------------

namespace {

RequestOutcome RunSync(Interpreter& interp, const std::string& code,
                       std::int64_t max_runtime_seconds = 0) {
    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto id = interp.Submit(code, false, handles, &submit_error, max_runtime_seconds);
    RequestOutcome outcome;
    if (!id) {
        outcome.error = submit_error;
        return outcome;
    }
    interp.WaitSync(*id, nullptr, std::chrono::steady_clock::now() + std::chrono::seconds(60),
                    &outcome);
    return outcome;
}

}  // namespace

TEST_CASE("a project's install lock does not hold up another project's",
          "[tools_python][env]") {
    // Regression: Lock() blocked on the project's mutex while still holding
    // the registry's, so one waiter on project A's install stalled Lock()
    // for every other project.
    auto& mutexes = tools_python::ProjectInstallMutex::Instance();
    TempDir a, b;
    auto held = mutexes.Lock(a.path());
    std::atomic<bool> got_a{false};
    std::thread waiter([&] {
        const auto lock = mutexes.Lock(a.path());
        got_a = true;
    });
    // Time for the waiter to park inside Lock(a) -- only what makes a
    // regression hang here likely; the fixed Lock(b) never waits on it.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
        const auto other = mutexes.Lock(b.path());
        CHECK(other.owns_lock());
    }
    CHECK_FALSE(got_a.load());
    held.unlock();
    waiter.join();
    CHECK(got_a.load());
}

TEST_CASE("a venv creation that fails is reported even when it left an interpreter",
          "[tools_python][env]") {
    // Regression: success was read off .venv/bin/python existing, and the
    // stdlib's venv leaves that behind when ensurepip fails (Debian without
    // python3-venv): the failure and its reason were dropped.
    TempDir dir;
    TempDir empty_path;  // no uv: the stdlib path runs
    ScopedEnv path("PATH", empty_path.path().c_str());
    const auto fake = empty_path.path() / "fake-python";
    {
        std::ofstream script(fake);
        script << "#!/bin/sh\n"
                  "/bin/mkdir -p \"$3/bin\" && : > \"$3/bin/python\"\n"
                  "echo 'ensurepip is not available' >&2\n"
                  "exit 1\n";
    }
    std::filesystem::permissions(fake, std::filesystem::perms::owner_all);
    PythonSettings settings;
    settings.python = fake.string();
    settings.install_timeout = 15;
    PythonSlice slice;
    slice.packages = {"example-pkg"};
    const auto plan = MakeEnvPlan(dir.path(), slice, settings);
    std::string error;
    tools_python::EnsureEnvironment(plan, settings, common::DefaultLogger(), &error);
    INFO(error);
    CHECK(std::filesystem::exists(plan.venv_python));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("could not create a virtual environment"));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("ensurepip is not available"));
}

TEST_CASE("code that replaces the SIGINT handler cannot expose the reply to a SIGINT",
          "[tools_python][interpreter][interrupt]") {
    // Regression: the driver put its handler back only after the reply, so
    // a SIGINT during the traceback (here: raised from the exception's own
    // __str__) met the code's SIG_DFL and killed the interpreter.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    auto interp = SpawnPlain(dir, settings);
    REQUIRE(interp != nullptr);
    const auto outcome = RunSync(*interp,
                                 "import os, signal\n"
                                 "signal.signal(signal.SIGINT, signal.SIG_DFL)\n"
                                 "class Boom(Exception):\n"
                                 "    def __str__(self):\n"
                                 "        os.kill(os.getpid(), signal.SIGINT)\n"
                                 "        return 'boom'\n"
                                 "raise Boom()\n");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.exc_type == "Boom");
    CHECK(outcome.exc_msg == "boom");
    REQUIRE(interp->alive());
    CHECK(RunSync(*interp, "6 * 7").result == "42");
}

TEST_CASE("an exception class whose name is not a string fails its request, not the driver",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    auto interp = SpawnPlain(dir, settings);
    REQUIRE(interp != nullptr);
    const auto outcome = RunSync(*interp,
                                 "class M(type):\n"
                                 "    @property\n"
                                 "    def __name__(cls):\n"
                                 "        return object()\n"
                                 "class E(Exception, metaclass=M):\n"
                                 "    pass\n"
                                 "raise E('x')\n");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.exc_msg == "x");
    // The driver sends no `error` on a failed run: no phantom section.
    CHECK(outcome.error.empty());
    const auto text = FormatOutcome("py-1", outcome, 0, 1 << 20);
    CHECK(text.find("--- error ---") == std::string::npos);
    REQUIRE(interp->alive());
    CHECK(RunSync(*interp, "6 * 7").result == "42");
}

TEST_CASE("the live stream and user stdin fds are not inherited by children",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    auto interp = SpawnPlain(dir, settings);
    REQUIRE(interp != nullptr);
    CHECK(RunSync(*interp, "import os\n(os.get_inheritable(4), os.get_inheritable(5))").result ==
          "(False, False)");
    // A sync result is its call's answer: it is not kept for python_output.
    CHECK(interp->TaskStatuses().empty());
}

TEST_CASE("request sources in linecache are bounded, the newest kept",
          "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    auto interp = SpawnPlain(dir, settings);
    REQUIRE(interp != nullptr);
    // The driver's bound, shrunk for the test: each source below is ~40 chars.
    REQUIRE(RunSync(*interp, "import __main__\n__main__._SOURCE_KEEP = 100").ok);
    for (int i = 0; i < 5; ++i) REQUIRE(RunSync(*interp, "x = 1  # padding padding padding").ok);
    const auto kept =
        RunSync(*interp, "import linecache\nsum(1 for k in linecache.cache if k.startswith('<py-'))");
    REQUIRE(kept.ok);
    CHECK(std::stoi(kept.result) <= 3);
    CHECK(std::stoi(kept.result) >= 1);
}

TEST_CASE("a queued request's line reaches the driver only after the running one replied",
          "[tools_python][interpreter][interrupt]") {
    // Regression: queued lines were written at once, so the driver started
    // the next request while the reader still counted the previous one as
    // running, and a deadline aimed at it interrupted its successor. The
    // running code looks at its own request pipe for the queued line.
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    auto interp = SpawnPlain(dir, settings);
    REQUIRE(interp != nullptr);
    RequestHandles handles;
    handles.session_lifetime = kLifetimeToken;
    std::string submit_error;
    const auto first = interp->Submit(
        "import gc, select\n"
        "r = next(o for o in gc.get_objects() if type(o).__name__ == '_LineReader')\n"
        "input()\n"
        "(bool(select.select([r._fd], [], [], 0)[0]), len(r._buf))",
        false, handles, &submit_error);
    REQUIRE(first.has_value());
    const auto second = interp->Submit("'second'", false, handles, &submit_error);
    REQUIRE(second.has_value());
    // Time for a regression's early write to land; the fixed reader never
    // makes it, so the checks below do not depend on this.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::string stdin_error;
    REQUIRE(interp->WriteStdin("go\n", &stdin_error) == 3);
    RequestOutcome outcome;
    REQUIRE(interp->WaitSync(*first, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::seconds(30),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    INFO(outcome.stderr_text);
    CHECK(outcome.result == "(False, 0)");
    REQUIRE(interp->WaitSync(*second, nullptr,
                             std::chrono::steady_clock::now() + std::chrono::seconds(30),
                             &outcome) == Interpreter::WaitOutcome::kCompleted);
    CHECK(outcome.result == "'second'");
}

TEST_CASE("python_output's grep listing stays within what one result may show",
          "[tools_python][tool][output]") {
    // Regression: the slice was capped, but each match's offset prefix was
    // not counted, so a slice of short lines came back several times larger.
    if (!HavePython3()) SKIP("python3 not available");
    ToolFixture f;
    f.settings.max_output_bytes = 64;
    CtxBuilder builder(f.dir.path());
    const auto run =
        f.Exec(builder, nlohmann::json{{"code", "print('a\\n' * 100, end='')"}, {"detach", true}});
    REQUIRE_FALSE(run.result.is_error);
    const std::string ack = run.result.content_text;
    const auto id = ack.substr(0, ack.find(' '));
    WaitFor([&] { return builder.injected->Has("completed"); }, std::chrono::seconds(10));

    const auto read = f.Output(
        nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 64}, {"grep", "a"}});
    REQUIRE_FALSE(read.result.is_error);
    const std::string& text = read.result.content_text;
    INFO(text);
    const auto first = text.find("[0] a\n");
    REQUIRE(first != std::string::npos);
    const auto cut = text.find("[matches cut at 64 bytes]");
    REQUIRE(cut != std::string::npos);
    CHECK(cut - first <= 64);
    // The next read starts at the first match not shown.
    CHECK(text.find("[next: offset=") != std::string::npos);

    // A grep that is not a string is refused, not ignored.
    CHECK(f.Output(nlohmann::json{{"task_id", id}, {"offset", 0}, {"length", 8}, {"grep", 7}})
              .result.is_error);
    f.Restart();
}

TEST_CASE("/python's bare listing runs beside a turn; restart does not",
          "[tools_python][command]") {
    tools_python::PythonCommand command(nullptr);
    commands::CommandArgs bare;
    CHECK(command.RunsBesideTurnFor(bare));
    commands::CommandArgs restart;
    restart.positional = {"restart"};
    CHECK_FALSE(command.RunsBesideTurnFor(restart));
    CHECK_FALSE(command.RunsBesideTurn());
}

TEST_CASE("the store's shutdown kills every interpreter", "[tools_python][interpreter]") {
    if (!HavePython3()) SKIP("python3 not available");
    TempDir dir;
    PythonSettings settings;
    settings.startup_timeout = 15;
    auto interp = SpawnPlain(dir, settings);
    REQUIRE(interp != nullptr);
    tools_python::InterpreterStore store;
    store.Add("s1", interp);
    store.KillAll("server shutting down");
    CHECK_FALSE(interp->alive());
    CHECK(store.List("").empty());
}

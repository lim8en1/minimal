// Background bash, tier 3: real processes, real pipes, real killpg -- but
// everything the deferred-completion surface needs is a test fake, because the
// surface is exactly three lifetime-safe handles on the ToolContext.
//
// The invariant under test twice over: a task OUTLIVES its invocation. The
// watcher is a detached thread, so every wait here goes through
// tests/support/deadline.hpp discipline -- a poll loop with a deadline; a hang
// reports a failure naming what was waited on, never a wedged suite.

#include <catch2/catch_test_macros.hpp>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "minimal/agent/injection_queue.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/sidecar/policy.hpp"
#include "minimal/sidecar/signal_testing.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_output_spill.hpp"

#include "background_registry.hpp"
#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using minimal::testing::TempDir;
using tools::BackgroundTaskEvent;
using tools::ToolContext;
using tools::ToolResult;
using tools_bash::BackgroundTaskRegistry;
using tools_bash::BashSessionStateStore;
using tools_bash::BashSettings;

namespace {

// Polls `done` until it flips or the deadline passes. The watcher is detached;
// a deadline without a hang-report is how a regression turns into a five-minute
// suite stall with no name attached.
bool WaitFor(const std::function<bool()>& done,
             std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

// What the watchers report into. Shared with every handle, never borrowed:
// a watcher is a detached thread that outlives the call that wired it
// (tools/tool.hpp: the handles are lifetime-safe), so a handle pointing into
// the Harness wrote a task's last event into a destroyed fixture whenever a
// test ended with a task still running -- a failed REQUIRE returns early.
struct Sinks {
    std::vector<llm::Message> injected;
    std::mutex injected_mu;
    std::vector<BackgroundTaskEvent> events;
    // How many results were staged when each terminal event arrived: the
    // producer contract (ToolContext::schedule_injection) is result first.
    std::vector<std::size_t> staged_at_end;
    std::mutex events_mu;
    // The live output channel is written by watcher threads and read by the
    // test thread -- an unsynchronized string here was a data race
    // (TSan-visible) whenever the test thread read while a watcher appended.
    std::string streamed;
    std::mutex streamed_mu;
    // Simulates a plugin handle callback that throws on the terminal event --
    // the watcher must contain it (a log line, the end sent again), never a
    // std::terminate that takes the whole test binary (and in production,
    // every session) down.
    std::atomic<bool> throw_on_terminal_event{false};
};

struct Harness {
    TempDir dir;
    BashSessionStateStore store;
    BackgroundTaskRegistry background;
    BashSettings settings;
    // The operator's cap a call gets on its context (tools.max_runtime_s);
    // none unless a test sets one.
    std::chrono::milliseconds max_runtime{0};

    // The deferred-completion fakes. `lifetime` is a real control block the
    // test can drop to simulate session death -- the same shape the session's
    // channels block has.
    std::shared_ptr<const void> lifetime = std::make_shared<int>(0);
    std::shared_ptr<Sinks> sinks = std::make_shared<Sinks>();
    // Every session a task was started under, for the teardown below.
    std::set<std::string> sessions;

    // A test that ends with a task still running (a failure, usually) ends
    // its session: the expired lifetime kills each task within a poll slice,
    // and waiting for that keeps its process group and its spill file in
    // `dir` from outliving the test.
    ~Harness() {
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

    // The session handles a background task keeps, the way the agent loop
    // wires them.
    void Wire(ToolContext& ctx) {
        sessions.insert(ctx.session_id);
        ctx.schedule_injection = [sinks = sinks](llm::Message message) {
            std::lock_guard<std::mutex> lock(sinks->injected_mu);
            sinks->injected.push_back(std::move(message));
            return true;
        };
        ctx.session_lifetime = lifetime;
        ctx.emit_task_event = [sinks = sinks](const BackgroundTaskEvent& event) {
            std::size_t staged = 0;
            {
                std::lock_guard<std::mutex> lock(sinks->injected_mu);
                staged = sinks->injected.size();
            }
            {
                std::lock_guard<std::mutex> events_lock(sinks->events_mu);
                sinks->events.push_back(event);
                if (event.state != BackgroundTaskEvent::State::kStarted) {
                    sinks->staged_at_end.push_back(staged);
                }
            }
            if (sinks->throw_on_terminal_event.load() &&
                event.state != BackgroundTaskEvent::State::kStarted) {
                throw std::runtime_error("simulated plugin failure");
            }
        };
        ctx.emit_output = [sinks = sinks](std::string_view chunk) {
            std::lock_guard<std::mutex> lock(sinks->streamed_mu);
            sinks->streamed += chunk;
        };
    }

    std::string Streamed() {
        std::lock_guard<std::mutex> lock(sinks->streamed_mu);
        return sinks->streamed;
    }

    struct Ack {
        tools::ToolResult result;
        std::string task_id;
        int pid = 0;
    };

    // Runs one background invocation to its acknowledgment. The tool call
    // itself must return immediately -- that is the mode's contract. Set
    // expect_ok=false for a call expected to be REFUSED (the limit).
    Ack Start(const std::string& command, const nlohmann::json& extra = {},
              const std::string& session_id = "s1", bool expect_ok = true) {
        auto tool = tools_bash::MakeBashTool(settings, store, background);
        nlohmann::json input = {{"command", command}, {"detach", true}};
        for (auto it = extra.begin(); it != extra.end(); ++it) input[it.key()] = it.value();

        ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = session_id;
        ctx.project_root = dir.path();
        ctx.tool_use_id = "tu-bg";
        Wire(ctx);
        ctx.max_runtime = max_runtime;

        const auto started = std::chrono::steady_clock::now();
        const auto result = tool->execute(input, ctx);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        INFO("background ack took " << elapsed << " ms: " << result.content_text);
        CHECK(result.is_error == !expect_ok);
        CHECK(elapsed < 2000);  // the ACK returns, not the command

        Ack ack;
        ack.result = result;
        if (!expect_ok) return ack;
        const auto& text = result.content_text;
        const auto task_marker = text.find("task bg-");
        REQUIRE(task_marker != std::string::npos);
        ack.task_id = text.substr(task_marker + 5,
                                  text.find(' ', task_marker + 5) - (task_marker + 5));
        const auto pid_marker = text.find("(pid ");
        REQUIRE(pid_marker != std::string::npos);
        ack.pid = std::stoi(text.substr(pid_marker + 5));
        return ack;
    }

    std::vector<llm::Message> Injections() {
        std::lock_guard<std::mutex> lock(sinks->injected_mu);
        return sinks->injected;
    }

    std::vector<BackgroundTaskEvent> Events() {
        std::lock_guard<std::mutex> events_lock(sinks->events_mu);
        return sinks->events;
    }

    std::vector<std::size_t> StagedAtEnd() {
        std::lock_guard<std::mutex> events_lock(sinks->events_mu);
        return sinks->staged_at_end;
    }

    // The task's terminal event is out -- after its result, so a test that
    // reads both waits for this, not for the result.
    bool Ended() { return !StagedAtEnd().empty(); }

    std::optional<BackgroundTaskEvent::State> TaskState(const std::string& id) {
        for (const auto& session : sessions) {
            for (const auto& task : background.List(session)) {
                if (task.id == id) return task.state;
            }
        }
        return std::nullopt;
    }
};

// The injected message, unpacked: a tool-result user message keyed to the
// original invocation, with (text, is_error).
struct Completion {
    bool present = false;
    bool is_error = false;
    std::string text;
};

Completion SingleCompletion(Harness& h) {
    Completion out;
    auto messages = h.Injections();
    if (messages.size() != 1) return out;
    REQUIRE(messages[0].role == llm::Role::User);
    REQUIRE(messages[0].content.size() == 1);
    // A task-result notification, never a tool_result: the spawn call was
    // already answered, and a second result for its id would be rejected.
    const auto* block = std::get_if<llm::TextBlock>(&messages[0].content.front());
    if (block == nullptr || !block->text.starts_with(common::kTaskResultTag)) return out;
    CHECK(block->text.find("tool_use_id=\"tu-bg\"") != std::string::npos);  // the ORIGINAL invocation
    CHECK_FALSE(agent::IsUserTextMessage(messages[0]));
    out.present = true;
    out.is_error = block->text.find("status=\"error\"") != std::string::npos;
    out.text = block->text;
    return out;
}

bool ReachedTerminal(BackgroundTaskEvent::State state) {
    return state != BackgroundTaskEvent::State::kStarted;
}

// The spill file a result's note names ("The full output is saved at <path>
// -- ..."), resolved under the project root; empty when no note names one.
std::filesystem::path SpillNamedIn(Harness& h, const std::string& text) {
    constexpr std::string_view kSavedAt = "The full output is saved at ";
    const auto at = text.find(kSavedAt);
    if (at == std::string::npos) return {};
    const auto start = at + kSavedAt.size();
    return h.dir.path() / text.substr(start, text.find(" --", start) - start);
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("a background task acks immediately and injects its result at completion",
          "[tools_bash][background]") {
    Harness h;
    const auto ack = h.Start("echo hello-background");

    // The result lands as a task-result notification naming the original
    // tool_use_id -- the shape a non-blocking subagent's completion uses.
    REQUIRE(WaitFor([&] { return h.Ended(); }));
    const auto completion = SingleCompletion(h);
    CHECK_FALSE(completion.is_error);
    CHECK(completion.text.find("hello-background") != std::string::npos);
    CHECK(completion.text.find("[background task " + ack.task_id + " completed]") !=
          std::string::npos);

    // STARTED before the ack returned; terminal state after.
    const auto events = h.Events();
    REQUIRE(events.size() == 2);
    CHECK(events.front().state == BackgroundTaskEvent::State::kStarted);
    CHECK(events.back().state == BackgroundTaskEvent::State::kCompleted);
    CHECK(events.back().task_id == ack.task_id);
    CHECK(events.back().pid == ack.pid);
}

TEST_CASE("a background task stages its result before it reports its end",
          "[tools_bash][background][order]") {
    // The producer contract: whoever sees the task end finds its result
    // staged. In the other order a session read settled in between -- no
    // task live, nothing queued -- and an until-idle run ended before the
    // turn the result woke. Both outcomes; a moved task is checked in its
    // own case below.
    Harness h;
    h.Start("echo ok");
    REQUIRE(WaitFor([&] { return h.Ended(); }));
    CHECK(h.StagedAtEnd() == std::vector<std::size_t>{1});

    Harness failing;
    failing.Start("exit 3");
    REQUIRE(WaitFor([&] { return failing.Ended(); }));
    CHECK(failing.StagedAtEnd() == std::vector<std::size_t>{1});
}

TEST_CASE("a failing background command injects an error result with its status",
          "[tools_bash][background]") {
    Harness h;
    const auto ack = h.Start("echo partial-output; exit 3");

    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
    const auto completion = SingleCompletion(h);
    CHECK(completion.is_error);
    CHECK(completion.text.find("partial-output") != std::string::npos);  // output leads the error
    CHECK(completion.text.find("[exit status: 3]") != std::string::npos);
    // Waited for, not read: the state is stored after the injection, so it
    // can still read running just after the result arrived.
    REQUIRE(WaitFor([&] {
        const auto state = h.TaskState(ack.task_id);
        return state && ReachedTerminal(*state);
    }));
    CHECK(h.TaskState(ack.task_id) == BackgroundTaskEvent::State::kFailed);
}

TEST_CASE("a background task streams output live and persists only the capped record",
          "[tools_bash][background]") {
    Harness h;
    h.settings.max_output_bytes = 2048;  // head 512 + tail 1536

    const auto ack = h.Start("yes background-stream | head -c 100000");

    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
    // The live channel is uncapped (lossy by design downstream): the watcher
    // pushed far more than the cap through emit_output.
    CHECK(h.Streamed().size() > 2048);
    // The injected record is the capped head+tail render, with the omission
    // marker -- identical semantics to a synchronous command's result block.
    const auto completion = SingleCompletion(h);
    CHECK(completion.text.size() < 4096);
    CHECK(completion.text.find("bytes omitted") != std::string::npos);
    CHECK(completion.text.find("background-stream") != std::string::npos);
    (void)ack;

    // And the whole output is saved where the result says, as for a
    // foreground command: the capped record alone hid the middle of the log.
    // Fails with the fix reverted (no note, no file).
    const auto spilled = SpillNamedIn(h, completion.text);
    REQUIRE(std::filesystem::is_regular_file(spilled));
    CHECK(std::filesystem::file_size(spilled) == 100000);
}

TEST_CASE("a background task is killed when the session's lifetime expires",
          "[tools_bash][background]") {
    Harness h;
    // A task that would otherwise run far past every deadline in the suite.
    const auto ack = h.Start("sleep 300");

    CHECK(h.TaskState(ack.task_id) == BackgroundTaskEvent::State::kStarted);

    // Session death: the watcher's lifetime poll is the ONLY kill mechanism --
    // no turn CancelToken is held, because cancelling the turn that started a
    // task must not kill the task. Expiry is bounded by the 100 ms poll slice.
    h.lifetime.reset();
    REQUIRE(WaitFor([&] {
        const auto state = h.TaskState(ack.task_id);
        return state && ReachedTerminal(*state);
    }));
    CHECK(h.TaskState(ack.task_id) == BackgroundTaskEvent::State::kKilled);

    // And the injected result is NOT sent: the session is gone. No injection
    // beyond anything from before the drop, and none will arrive.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(h.Injections().empty());
}

TEST_CASE("a background task honours the operator's cap and reports the timeout",
          "[tools_bash][background]") {
    Harness h;
    // No timeout supplied: the operator's cap IS the budget. Small cap, long task.
    h.max_runtime = std::chrono::milliseconds(300);
    const auto ack = h.Start("sleep 30");

    REQUIRE(WaitFor([&] {
        const auto state = h.TaskState(ack.task_id);
        return state && ReachedTerminal(*state);
    }, std::chrono::seconds(10)));
    CHECK(h.TaskState(ack.task_id) == BackgroundTaskEvent::State::kTimedOut);
    const auto completion = SingleCompletion(h);
    REQUIRE(completion.present);
    CHECK(completion.is_error);
    CHECK(completion.text.find("[timed out after 300 ms; process group killed]") !=
          std::string::npos);
    // The shell is reaped (no longer our child: ECHILD) and nothing is left in
    // its group -- asked without signalling an id that may be reused by now.
    siginfo_t info{};
    CHECK(waitid(P_PID, static_cast<id_t>(ack.pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0);
    CHECK(errno == ECHILD);
    CHECK(WaitFor([&] { return !minimal::sidecar::testing::GroupHasLiveMemberForTesting(ack.pid); }));
}

TEST_CASE("a background timeout footer speaks seconds, the unit of the timeout input",
          "[tools_bash][background]") {
    // The watcher's footer used raw milliseconds while the model passes
    // seconds; it now shares the foreground formatter.
    CHECK(tools_bash::FormatDuration(600000) == "600 s");
    CHECK(tools_bash::FormatDuration(300) == "300 ms");
}

TEST_CASE("ctrl+alt+b's footer rounds measured spans to seconds", "[tools_bash][background]") {
    // Elapsed and remaining times are measurements, never whole seconds:
    // through FormatDuration they read "1798765 ms left".
    CHECK(tools_bash::FormatSpan(1798765) == "1799 s");
    CHECK(tools_bash::FormatSpan(1200) == "1 s");
    CHECK(tools_bash::FormatSpan(120000) == "120 s");
    CHECK(tools_bash::FormatSpan(300) == "under 1 s");
    // Nothing elapsed yet, or a deadline already past: never "0 s" or "-3 s".
    CHECK(tools_bash::FormatSpan(0) == "under 1 s");
    CHECK(tools_bash::FormatSpan(-3000) == "under 1 s");
}

TEST_CASE("a detached task whose shell exits but grandchild holds the pipe completes at idle",
          "[tools_bash][background]") {
    // The nohup/& trap inside a DETACHED task: `sleep 30 &` with no redirect
    // keeps the output pipe open after the shell exits. Before the
    // idle-after-reap rule the watcher held the task to its deadline and
    // reported "timed out"; now the shell is reaped, the idle window (2 s)
    // expires, and the injected result is the shell's own completion plus the
    // teaching note.
    Harness h;
    const auto ack = h.Start("sleep 30 &");

    REQUIRE(WaitFor([&] {
        const auto state = h.TaskState(ack.task_id);
        return state && ReachedTerminal(*state);
    }, std::chrono::seconds(10)));
    CHECK(h.TaskState(ack.task_id) == BackgroundTaskEvent::State::kCompleted);

    const auto completion = SingleCompletion(h);
    REQUIRE(completion.present);
    CHECK_FALSE(completion.is_error);  // the shell itself exited 0
    CHECK(completion.text.find(
              "a process this task left running is holding the output pipe") !=
          std::string::npos);
}

TEST_CASE("the per-session background task limit refuses without blocking",
          "[tools_bash][background]") {
    Harness h;
    h.settings.max_background_tasks = 2;

    const auto first = h.Start("sleep 30");
    const auto second = h.Start("sleep 30");
    REQUIRE(h.background.CountRunning("s1") == 2);

    // Refusal, not a wait: the model adapts to the error instead of hanging.
    auto refused = h.Start("sleep 30", {}, "s1", /*expect_ok=*/false);
    CHECK(refused.result.content_text.find("background task limit reached") !=
          std::string::npos);

    // Cleanup: expire the session so the watchers reap their sleepers.
    h.lifetime.reset();
    REQUIRE(WaitFor([&] { return h.background.CountRunning("s1") == 0; },
                    std::chrono::seconds(10)));
    (void)first;
    (void)second;
}

TEST_CASE("a refused background start never spawns the command",
          "[tools_bash][background]") {
    // Regression: Start() forked+exec'd the command BEFORE the per-session
    // limit was checked (the authoritative check lives inside
    // TaskRegistry::Start, reached only after the spawn), so a refused call
    // still ran -- a short command like `touch` completes before the
    // immediate SIGKILL, leaving its side effect despite the model being
    // told it never ran.
    Harness h;
    h.settings.max_background_tasks = 1;
    const auto first = h.Start("sleep 30");
    REQUIRE(h.background.CountRunning("s1") == 1);

    const auto marker = h.dir.path() / "should-not-exist";
    auto refused = h.Start("touch " + marker.string(), {}, "s1", /*expect_ok=*/false);
    CHECK(refused.result.content_text.find("background task limit reached") !=
          std::string::npos);
    // Give a would-be spawn every chance to land before asserting its absence.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_FALSE(std::filesystem::exists(marker));

    h.lifetime.reset();
    REQUIRE(WaitFor([&] { return h.background.CountRunning("s1") == 0; },
                    std::chrono::seconds(10)));
    (void)first;
}

TEST_CASE("a background command never adopts session cwd or environment",
          "[tools_bash][background]") {
    Harness h;
    // The wrapper reports final state on fd 9 -- the watcher drains the
    // channel (a child blocked writing it never exits) but must not adopt it:
    // by the time a background task reports, its cwd/env is stale, and
    // adopting would stomp whatever foreground calls set up in between.
    const auto ack = h.Start("cd /tmp && export MINIMAL_BG_MARKER=1");

    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
    // Compared canonically: the seed is the project root, whatever the OS
    // symlinks (/var -> /private/var on macOS) make it look like. ADOPTED
    // state would be /tmp and the marker env -- that is what must be absent.
    const auto state = h.store.Snapshot("s1", h.dir.path());
    std::error_code ec;
    CHECK(state.cwd == std::filesystem::weakly_canonical(h.dir.path(), ec));
    CHECK(state.env.find("MINIMAL_BG_MARKER") == state.env.end());
    (void)ack;
}

TEST_CASE("a throwing handle callback costs a log line, not the process",
          "[tools_bash][background]") {
    // The watcher is a detached thread -- an exception escaping a thread
    // function calls std::terminate and takes the whole process with it. It is
    // also the one plugin seam that must OUTLIVE its invocation, so the
    // executor's guard does not cover it: the watcher must. A callback that
    // throws on the terminal event degrades to a log line and a second try,
    // never a dead server -- and the task keeps the outcome its result,
    // staged before the event, already reported: no kFailed contradicting
    // a completed result.
    Harness h;
    h.sinks->throw_on_terminal_event.store(true);
    const auto ack = h.Start("true");
    REQUIRE(WaitFor([&] {
        const auto state = h.TaskState(ack.task_id);
        return state.has_value() && ReachedTerminal(*state);
    }));
    CHECK(h.TaskState(ack.task_id) == BackgroundTaskEvent::State::kCompleted);
    const auto completion = SingleCompletion(h);
    CHECK(completion.present);
    CHECK_FALSE(completion.is_error);
    // The end reached the sink (it threw after recording it) -- twice, the
    // retry with the same outcome -- and never as a failure.
    bool completed = false;
    for (const auto& event : h.Events()) {
        CHECK(event.state != BackgroundTaskEvent::State::kFailed);
        completed = completed || event.state == BackgroundTaskEvent::State::kCompleted;
    }
    CHECK(completed);
}

TEST_CASE("background tasks are tracked per session and erased with it",
          "[tools_bash][background]") {    Harness h;
    const auto ack = h.Start("echo done-session-a", {}, "session-a");
    // Terminal state, not the injection: the state is stored after the
    // injection, so it is the quiescence point (all watcher writes done).
    REQUIRE(WaitFor([&] {
        for (const auto& task : h.background.List("session-a")) {
            if (task.id == ack.task_id) return ReachedTerminal(task.state);
        }
        return false;
    }));

    // Another session's listing is unaffected.
    CHECK(h.background.List("session-b").empty());
    REQUIRE(h.background.List("session-a").size() == 1);
    CHECK(h.background.List("session-a").front().state ==
          BackgroundTaskEvent::State::kCompleted);

    // A stale end -- the session resumed under its id, its lifetime live --
    // leaves the records: they are the live session's.
    h.background.EraseSession("session-a");
    CHECK(h.background.List("session-a").size() == 1);

    // Teardown drops the records; the finished watcher (already done) had no
    // registry dependency, so this is pure bookkeeping.
    h.lifetime.reset();
    h.background.EraseSession("session-a");
    CHECK(h.background.List("session-a").empty());
    (void)ack;
}

namespace {

// A FOREGROUND invocation the "operator" moves to the background (ctrl+alt+b)
// once `marker` shows up on the live channel -- a content trigger, not a
// sleep, so the press provably lands mid-run.
ToolResult RunForegroundAndPress(Harness& h, const std::string& command,
                                 const std::string& marker) {
    auto tool = tools_bash::MakeBashTool(h.settings, h.store, h.background);
    ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = h.dir.path();
    ctx.tool_use_id = "tu-bg";
    ctx.cancel_token = std::make_shared<tools::CancelToken>();
    ctx.background_base = ctx.cancel_token->BackgroundGeneration();
    h.Wire(ctx);

    const auto token = ctx.cancel_token;
    std::thread presser([&h, token, marker] {
        if (WaitFor([&] { return h.Streamed().find(marker) != std::string::npos; })) {
            token->RequestBackground();
        }
    });
    auto result = tool->execute({{"command", command}}, ctx);
    presser.join();
    return result;
}

// A FOREGROUND invocation under the operator's foreground wait
// (ToolContext::auto_detach): no press, only the clock.
ToolResult RunForegroundWithAutoDetach(Harness& h, const std::string& command,
                                       std::chrono::milliseconds auto_detach,
                                       std::chrono::milliseconds max_runtime = {},
                                       const nlohmann::json& extra = {}) {
    auto tool = tools_bash::MakeBashTool(h.settings, h.store, h.background);
    nlohmann::json input = {{"command", command}};
    for (auto it = extra.begin(); it != extra.end(); ++it) input[it.key()] = it.value();
    ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = h.dir.path();
    ctx.tool_use_id = "tu-bg";
    ctx.cancel_token = std::make_shared<tools::CancelToken>();
    ctx.background_base = ctx.cancel_token->BackgroundGeneration();
    h.Wire(ctx);
    ctx.auto_detach = auto_detach;
    ctx.max_runtime = max_runtime;
    return tool->execute(input, ctx);
}

}  // namespace

TEST_CASE("a command still running after the operator's wait continues in the background",
          "[tools_bash][background][auto_detach]") {
    // The model guessed no deadline, and none killed the work: after the
    // foreground wait the call returns, the process lives on as a task, and
    // the rest of its output and its exit status arrive as its result.
    Harness h;
    const auto started = std::chrono::steady_clock::now();
    const auto ack = RunForegroundWithAutoDetach(
        h, "echo before-wait; sleep 1.5; echo after-wait; exit 3", std::chrono::milliseconds(400));
    const auto waited = std::chrono::steady_clock::now() - started;
    CHECK(waited >= std::chrono::milliseconds(390));
    CHECK(waited < std::chrono::milliseconds(1400));
    INFO(ack.content_text);
    CHECK_FALSE(ack.is_error);
    CHECK(ack.content_text.find("before-wait") != std::string::npos);
    CHECK(ack.content_text.find("after-wait") == std::string::npos);
    CHECK(ack.content_text.find("[still running after ") != std::string::npos);
    CHECK(ack.content_text.find("it continues in the background as task bg-") !=
          std::string::npos);
    CHECK(ack.content_text.find("moved to the background by the user") == std::string::npos);
    // How the rest arrives, and the way to wait for it in this turn.
    CHECK(ack.content_text.find("<task-result tool_use_id=\"tu-bg\"") != std::string::npos);
    CHECK(ack.content_text.find("wait_task") != std::string::npos);
    // No timeout of the model's: no "left of its timeout".
    CHECK(ack.content_text.find("left of its timeout") == std::string::npos);

    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
    const auto completion = SingleCompletion(h);
    CHECK(completion.is_error);
    CHECK(completion.text.find("after-wait") != std::string::npos);
    CHECK(completion.text.find("[exit status: 3]") != std::string::npos);
}

TEST_CASE("a command that finishes inside the operator's wait is an ordinary result",
          "[tools_bash][background][auto_detach]") {
    Harness h;
    const auto result =
        RunForegroundWithAutoDetach(h, "sleep 0.1; echo quick", std::chrono::seconds(5));
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "quick\n");
    CHECK(h.background.CountRunning("s1") == 0);
    CHECK(h.Injections().empty());
}

TEST_CASE("an automatic move refused at the task limit keeps waiting, and tries once",
          "[tools_bash][background][auto_detach]") {
    Harness h;
    h.settings.max_background_tasks = 1;
    const auto blocker = h.Start("sleep 30");
    REQUIRE(h.background.CountRunning("s1") == 1);

    const auto result = RunForegroundWithAutoDetach(
        h, "echo first-half; sleep 0.8; echo second-half", std::chrono::milliseconds(200));
    INFO(result.content_text);
    // Refused, never killed: the command ran to its end in the foreground.
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("second-half") != std::string::npos);
    CHECK(result.content_text.find("continues in the background") == std::string::npos);
    // Said once on the row, not once per drain slice.
    const auto streamed = h.Streamed();
    const auto first = streamed.find("not moved to the background");
    REQUIRE(first != std::string::npos);
    CHECK(streamed.find("not moved to the background", first + 1) == std::string::npos);

    h.lifetime.reset();
    REQUIRE(WaitFor([&] { return h.background.CountRunning("s1") == 0; },
                    std::chrono::seconds(10)));
    (void)blocker;
}

TEST_CASE("a moved command still dies at the operator's cap, counted from its start",
          "[tools_bash][background][auto_detach]") {
    // The cap bounds the whole run, the foreground part included: moving to
    // the background is no way past it.
    // Moved at 500 ms under a 1000 ms cap: counted from the start, the kill
    // lands near 1000 ms; a deadline restarted at the move would land near
    // 1500 ms.
    Harness h;
    const auto started = std::chrono::steady_clock::now();
    const auto ack = RunForegroundWithAutoDetach(h, "sleep 30", std::chrono::milliseconds(500),
                                                 std::chrono::milliseconds(1000));
    INFO(ack.content_text);
    CHECK(ack.content_text.find("continues in the background") != std::string::npos);
    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }, std::chrono::seconds(10)));
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed >= std::chrono::milliseconds(950));
    CHECK(elapsed < std::chrono::milliseconds(1400));
    const auto completion = SingleCompletion(h);
    CHECK(completion.is_error);
    CHECK(completion.text.find("timed out after") != std::string::npos);
}

TEST_CASE("a moved command whose timeout the cap cut says so in its ack",
          "[tools_bash][background][auto_detach]") {
    // Regression: the ack gave the time left only for a timeout under the
    // cap, so a capped one said nothing of its deadline.
    Harness h;
    const auto ack =
        RunForegroundWithAutoDetach(h, "sleep 30", std::chrono::milliseconds(200),
                                    std::chrono::seconds(60), {{"timeout", 600}});
    INFO(ack.content_text);
    CHECK(ack.content_text.find("continues in the background") != std::string::npos);
    CHECK(ack.content_text.find("left: its timeout was capped at the longest a command may run") !=
          std::string::npos);
}

TEST_CASE("a command moved to the background dies with its session",
          "[tools_bash][background][auto_detach]") {
    // An adopted task is a background task like any other: the session's
    // end kills its process group, and no result is injected after.
    Harness h;
    const auto ack = RunForegroundWithAutoDetach(h, "echo started; sleep 30",
                                                 std::chrono::milliseconds(200));
    INFO(ack.content_text);
    REQUIRE(ack.content_text.find("continues in the background") != std::string::npos);
    const auto pid_at = ack.content_text.find("(pid ");
    REQUIRE(pid_at != std::string::npos);
    const int pid = std::stoi(ack.content_text.substr(pid_at + 5));
    REQUIRE(h.background.CountRunning("s1") == 1);

    h.lifetime.reset();
    REQUIRE(WaitFor([&] { return h.background.CountRunning("s1") == 0; },
                    std::chrono::seconds(10)));
    const auto events = h.Events();
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().state == BackgroundTaskEvent::State::kKilled);
    CHECK(killpg(pid, 0) != 0);  // the group is gone
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(h.Injections().empty());
}

TEST_CASE("ctrl+alt+b moves a running foreground command to the background",
          "[tools_bash][background][handoff]") {
    Harness h;
    const auto started = std::chrono::steady_clock::now();
    const auto ack =
        RunForegroundAndPress(h, "echo before-press; sleep 1; echo after-press; exit 4",
                              "before-press");
    // The call returned at the press, not at the command's end.
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(900));
    INFO(ack.content_text);
    CHECK_FALSE(ack.is_error);
    CHECK(ack.content_text.find("before-press") != std::string::npos);  // output so far
    CHECK(ack.content_text.find("after-press") == std::string::npos);
    CHECK(ack.content_text.find("moved to the background by the user") != std::string::npos);
    // The footer's spans are rounded seconds, never raw milliseconds.
    CHECK(ack.content_text.find(" ms") == std::string::npos);
    CHECK(ack.display.value("background_task", "").starts_with("bg-"));

    // The rest arrives the way a detached task's result does, keyed to the
    // original invocation, with the command's real exit status.
    REQUIRE(WaitFor([&] { return h.Ended(); }));
    const auto completion = SingleCompletion(h);
    CHECK(completion.is_error);
    CHECK(completion.text.find("after-press") != std::string::npos);
    CHECK(completion.text.find("[exit status: 4]") != std::string::npos);

    const auto events = h.Events();
    REQUIRE(events.size() == 2);
    CHECK(events.front().state == BackgroundTaskEvent::State::kStarted);
    CHECK(events.back().state == BackgroundTaskEvent::State::kFailed);
    CHECK(h.StagedAtEnd() == std::vector<std::size_t>{1});  // result first
}

TEST_CASE("ctrl+alt+b at the task limit keeps the command in the foreground",
          "[tools_bash][background][handoff]") {
    Harness h;
    h.settings.max_background_tasks = 1;
    const auto blocker = h.Start("sleep 30");
    REQUIRE(h.background.CountRunning("s1") == 1);

    const auto result =
        RunForegroundAndPress(h, "echo first-half; sleep 0.3; echo second-half", "first-half");
    INFO(result.content_text);
    // Refused, never killed: the command ran to its end in the foreground,
    // and its whole output (both sides of the refused press) is the result.
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("first-half") != std::string::npos);
    CHECK(result.content_text.find("second-half") != std::string::npos);
    CHECK(result.content_text.find("moved to the background") == std::string::npos);
    // The operator watching the row is told why nothing moved.
    CHECK(h.Streamed().find("not moved to the background: background task limit reached") !=
          std::string::npos);

    h.lifetime.reset();
    REQUIRE(WaitFor([&] { return h.background.CountRunning("s1") == 0; },
                    std::chrono::seconds(10)));
    (void)blocker;
}

TEST_CASE("a background request from before the call started does not move it",
          "[tools_bash][background][handoff]") {
    Harness h;
    auto tool = tools_bash::MakeBashTool(h.settings, h.store, h.background);
    ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = h.dir.path();
    ctx.schedule_injection = [](llm::Message) { return true; };
    ctx.session_lifetime = h.lifetime;
    ctx.cancel_token = std::make_shared<tools::CancelToken>();
    // A press for an EARLIER call of the turn: the executor snapshots the
    // generation after it, so this call must not see it.
    ctx.cancel_token->RequestBackground();
    ctx.background_base = ctx.cancel_token->BackgroundGeneration();
    const auto result = tool->execute({{"command", "sleep 0.2; echo ran-in-foreground"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("ran-in-foreground") != std::string::npos);
    CHECK(h.background.CountRunning("s1") == 0);
}

TEST_CASE("ctrl+alt+b's acknowledgment says where the shell is", "[tools_bash][background][handoff]") {
    // A result that adopts no state still carries the standing cwd note: the
    // description reads a missing line as "at the project root".
    Harness h;
    std::filesystem::create_directories(h.dir.path() / "sub");
    const auto seeded = h.store.Snapshot("s1", h.dir.path());
    const auto sub = std::filesystem::canonical(h.dir.path() / "sub");
    h.store.SetState("s1", seeded.generation, sub, seeded.env);

    const auto ack = RunForegroundAndPress(h, "echo before-press; sleep 1", "before-press");
    INFO(ack.content_text);
    CHECK(ack.content_text.find("moved to the background by the user") != std::string::npos);
    const std::string note =
        "[cwd: " + sub.string() + "; project_root: " + h.dir.path().string() + "]";
    const auto at = ack.content_text.find(note);
    CHECK(at != std::string::npos);
    CHECK(ack.content_text.find("[cwd: ", at + 1) == std::string::npos);  // once
    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
}

TEST_CASE("a refused ctrl+alt+b keeps one spill file with the whole output",
          "[tools_bash][background][handoff]") {
    // The retried drain opened a second spill under the same tool_use_id:
    // O_TRUNC wiped the part the first drain had saved, while the result
    // still said the file held the full output. One spill now spans every
    // drain of the call.
    Harness h;
    h.settings.max_output_bytes = 1024;
    h.settings.max_background_tasks = 1;
    const auto blocker = h.Start("sleep 30");
    REQUIRE(h.background.CountRunning("s1") == 1);

    SECTION("the part before the press was cut too") {
        // 5000 bytes of each: the order and the sizes prove both parts are in.
        const auto result = RunForegroundAndPress(
            h, "yes first-half | head -c 5000; sleep 0.3; yes second-half | head -c 5000",
            "first-half");
        INFO(result.content_text);
        // The cap is the call's: each drain capped afresh showed up to twice
        // max_output_bytes.
        CHECK(result.content_text.find("cut to 1024 of 10000 bytes") != std::string::npos);
        // Refused, so the file is the whole output: no "ends where it moved".
        CHECK(result.content_text.find("[the saved file ends where") == std::string::npos);
        CHECK(result.content_text.find("[Output cut to") < 1024 + 2 * 64);  // + omission markers
        const auto spilled = SpillNamedIn(h, result.content_text);
        REQUIRE(std::filesystem::is_regular_file(spilled));
        const auto saved = ReadFile(spilled);
        CHECK(saved.size() == 10000);
        CHECK(saved.starts_with("first-half\n"));
        CHECK(saved.substr(5000).starts_with("second-half\n"));
    }
    SECTION("only the part after the press was cut") {
        const auto result = RunForegroundAndPress(
            h, "echo first-half; sleep 0.3; yes second-half | head -c 5000", "first-half");
        INFO(result.content_text);
        CHECK(result.content_text.find("cut to 1024 of 5011 bytes") != std::string::npos);
        const auto saved = ReadFile(SpillNamedIn(h, result.content_text));
        CHECK(saved.size() == 5011);
        CHECK(saved.starts_with("first-half\nsecond-half\n"));
    }

    h.lifetime.reset();
    REQUIRE(WaitFor([&] { return h.background.CountRunning("s1") == 0; },
                    std::chrono::seconds(10)));
    (void)blocker;
}

TEST_CASE("a ctrl+alt+b-moved command's own spill says where it starts",
          "[tools_bash][background][handoff]") {
    // Its background part spills to <tool_use_id>-background.txt, whose note
    // says "the full output" while it holds only the part after the move.
    Harness h;
    h.settings.max_output_bytes = 1024;
    const auto ack = RunForegroundAndPress(
        h, "echo before-press; sleep 0.3; yes after-press | head -c 5000", "before-press");
    CHECK(ack.content_text.find("moved to the background by the user") != std::string::npos);
    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
    const auto completion = SingleCompletion(h);
    INFO(completion.text);
    const auto spilled = SpillNamedIn(h, completion.text);
    CHECK(spilled.filename() == "tu-bg-background.txt");
    CHECK(std::filesystem::file_size(spilled) == 5000);
    CHECK(completion.text.find("[the saved file starts where the command moved to the "
                               "background") != std::string::npos);
}

TEST_CASE("a ctrl+alt+b move after the foreground part spilled says where its file ends",
          "[tools_bash][background][handoff]") {
    // The call's own spill holds only what ran before the move, yet its note
    // called it "the full output": the rest is the task's, in its result.
    Harness h;
    h.settings.max_output_bytes = 1024;
    const auto ack = RunForegroundAndPress(
        h, "yes before-press | head -c 5000; echo pressed-here; sleep 1; echo after-press",
        "pressed-here");
    INFO(ack.content_text);
    REQUIRE(ack.content_text.find("moved to the background by the user") != std::string::npos);
    // The press waits for the marker, so all of the foreground part was read.
    CHECK(ack.content_text.find("cut to 1024 of 5013 bytes") != std::string::npos);
    const auto spilled = SpillNamedIn(h, ack.content_text);
    CHECK(spilled.filename() == "tu-bg.txt");
    CHECK(std::filesystem::file_size(spilled) == 5013);
    CHECK(ack.content_text.find("[the saved file ends where the command moved to the "
                                "background") != std::string::npos);

    REQUIRE(WaitFor([&] { return SingleCompletion(h).present; }));
    CHECK(SingleCompletion(h).text.find("after-press") != std::string::npos);
}

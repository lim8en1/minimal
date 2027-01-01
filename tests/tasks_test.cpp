// Tests for the tasks server plugin's logic: the index folded from
// OnBackgroundTask events, the RPC/endpoint, the push hub, the observer,
// /tasks, and the wait_tasks tool. plugin.cpp (the extern "C" entry points) stays out, like every
// other bundled plugin.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "task_index.hpp"
#include "tasks_command.hpp"
#include "tasks_endpoint.hpp"
#include "tasks_hub.hpp"
#include "tasks_observer.hpp"
#include "tasks_rpc_service.hpp"
#include "task_waiters.hpp"
#include "wait_tasks_tool.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/agent/injection_queue.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/turn_notices.hpp"

using namespace minimal;
using namespace std::chrono_literals;
using minimal::tasks::State;
using minimal::tasks::TaskIndex;

namespace {

// A hand-cranked clock: elapsed times are exact.
struct ManualClock {
    std::chrono::steady_clock::time_point now{};
    TaskIndex::Clock fn() {
        return [this] { return now; };
    }
};

tools::BackgroundTaskEvent Event(const std::string& id, State state,
                                 const std::string& tool = "bash",
                                 const std::string& command = "make") {
    tools::BackgroundTaskEvent event;
    event.task_id = id;
    event.tool_use_id = "call-" + id;
    event.tool_name = tool;
    event.command = command;
    event.pid = 42;
    event.state = state;
    return event;
}

class RecordingSink final : public plugins::PluginSubscriptionSink {
public:
    bool Push(std::string json_payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        payloads_.push_back(nlohmann::json::parse(json_payload));
        return true;
    }
    std::vector<nlohmann::json> TaskPushes() {
        std::lock_guard<std::mutex> lock(mtx_);
        std::vector<nlohmann::json> out;
        for (const auto& p : payloads_) {
            if (p.at("type") == "tasks") out.push_back(p);
        }
        return out;
    }

private:
    std::mutex mtx_;
    std::vector<nlohmann::json> payloads_;
};

template <typename Pred>
bool WaitFor(Pred&& pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

agent::SessionInfo Info(const std::string& id) {
    agent::SessionInfo info;
    info.session_id = id;
    return info;
}

}  // namespace

TEST_CASE("the index folds a task's lifecycle into one row", "[tasks]") {
    ManualClock clock;
    TaskIndex index(clock.fn());

    CHECK(index.Apply("s1", Event("bg-1", State::kStarted)));
    clock.now += 5s;
    auto tasks = index.List("s1");
    REQUIRE(tasks.size() == 1);
    CHECK(tasks[0].state == State::kStarted);
    CHECK(tasks[0].elapsed_ms == 5000);
    CHECK(tasks[0].tool == "bash");
    CHECK(tasks[0].label == "make");
    CHECK(tasks[0].tool_use_id == "call-bg-1");

    CHECK(index.Apply("s1", Event("bg-1", State::kCompleted)));
    clock.now += 60s;
    tasks = index.List("s1");
    REQUIRE(tasks.size() == 1);
    CHECK(tasks[0].state == State::kCompleted);
    CHECK(tasks[0].elapsed_ms == 5000);  // frozen at the finish

    // Terminal is final: a duplicate, or a late STARTED, changes nothing.
    CHECK_FALSE(index.Apply("s1", Event("bg-1", State::kFailed)));
    CHECK_FALSE(index.Apply("s1", Event("bg-1", State::kStarted)));
    CHECK(index.List("s1")[0].state == State::kCompleted);

    CHECK(index.List("other").empty());
}

TEST_CASE("the index separates producers whose ids collide", "[tasks]") {
    TaskIndex index;
    index.Apply("s1", Event("1", State::kStarted, "bash"));
    index.Apply("s1", Event("1", State::kStarted, "python_exec"));
    index.Apply("s1", Event("1", State::kCompleted, "python_exec"));
    const auto tasks = index.List("s1");
    REQUIRE(tasks.size() == 2);
    CHECK(tasks[0].tool == "bash");
    CHECK(tasks[0].state == State::kStarted);
    CHECK(tasks[1].tool == "python_exec");
    CHECK(tasks[1].state == State::kCompleted);
}

TEST_CASE("the index lists running oldest first, then finished newest first", "[tasks]") {
    ManualClock clock;
    TaskIndex index(clock.fn());
    for (const char* id : {"a", "b", "c", "d"}) {
        index.Apply("s1", Event(id, State::kStarted));
        clock.now += 1s;
    }
    index.Apply("s1", Event("a", State::kCompleted));
    clock.now += 1s;
    index.Apply("s1", Event("c", State::kTimedOut));

    std::vector<std::string> order;
    for (const auto& task : index.List("s1")) order.push_back(task.id);
    CHECK(order == std::vector<std::string>{"b", "d", "c", "a"});
}

TEST_CASE("the index keeps a terminal event for a task it never saw start", "[tasks]") {
    TaskIndex index;
    CHECK(index.Apply("s1", Event("bg-9", State::kFailed)));
    const auto tasks = index.List("s1");
    REQUIRE(tasks.size() == 1);
    CHECK(tasks[0].state == State::kFailed);
    CHECK(tasks[0].elapsed_ms == 0);
}

TEST_CASE("the index prunes the oldest finished tasks, never a running one", "[tasks]") {
    ManualClock clock;
    TaskIndex index(clock.fn(), /*max_finished=*/2);
    index.Apply("s1", Event("live", State::kStarted));
    for (const char* id : {"f1", "f2", "f3"}) {
        index.Apply("s1", Event(id, State::kStarted));
        clock.now += 1s;
        index.Apply("s1", Event(id, State::kCompleted));
    }
    std::vector<std::string> ids;
    for (const auto& task : index.List("s1")) ids.push_back(task.id);
    CHECK(ids == std::vector<std::string>{"live", "f3", "f2"});
}

TEST_CASE("the index drops a session and reports whether it held anything", "[tasks]") {
    TaskIndex index;
    index.Apply("s1", Event("a", State::kStarted));
    index.Apply("s2", Event("b", State::kStarted));
    CHECK(index.SessionIds() == std::vector<std::string>{"s1", "s2"});
    CHECK(index.EraseSession("s1"));
    CHECK_FALSE(index.EraseSession("s1"));
    CHECK(index.SessionIds() == std::vector<std::string>{"s2"});
}

TEST_CASE("list answers named sessions with tasks, or every one", "[tasks]") {
    TaskIndex index;
    index.Apply("s1", Event("a", State::kStarted));
    index.Apply("s2", Event("b", State::kStarted, "python_exec", "print(1)"));
    tasks::TasksRpcService rpc(index);

    auto reply = rpc.Handle("list", R"({"session_ids":["s2","nope"]})");
    REQUIRE(reply.ok);
    auto body = nlohmann::json::parse(reply.payload);
    REQUIRE(body.at("sessions").size() == 1);
    CHECK(body.at("sessions")[0].at("session_id") == "s2");
    const auto& task = body.at("sessions")[0].at("tasks")[0];
    CHECK(task.at("id") == "b");
    CHECK(task.at("tool") == "python_exec");
    CHECK(task.at("label") == "print(1)");
    CHECK(task.at("state") == "running");
    CHECK(task.at("pid") == 42);
    CHECK(task.contains("elapsed_ms"));

    reply = rpc.Handle("list", "");
    REQUIRE(reply.ok);
    CHECK(nlohmann::json::parse(reply.payload).at("sessions").size() == 2);

    CHECK_FALSE(rpc.Handle("get", "{}").ok);
    CHECK_FALSE(rpc.Handle("list", "not json").ok);
    CHECK_FALSE(rpc.Handle("list", R"({"session_ids":"s1"})").ok);
    CHECK_FALSE(rpc.Handle("list", R"({"session_ids":[1]})").ok);
    CHECK_FALSE(rpc.Handle("list", R"({"session_ids":[""]})").ok);
    // A repeated id is answered once.
    const auto repeated = rpc.Handle("list", R"({"session_ids":["s1","s1"]})");
    REQUIRE(repeated.ok);
    CHECK(nlohmann::json::parse(repeated.payload).at("sessions").size() == 1);
    nlohmann::json too_many = {{"session_ids", nlohmann::json::array()}};
    for (std::size_t i = 0; i <= tasks::kMaxListSessionIds; ++i) {
        too_many["session_ids"].push_back(std::to_string(i));
    }
    CHECK_FALSE(rpc.Handle("list", too_many.dump()).ok);

    // The endpoint is the same method; a refusal throws PluginRefusal, an
    // answer for the caller rather than a plugin fault.
    tasks::TasksHub hub(index, 10ms, 1ms);
    tasks::TasksEndpoint endpoint(rpc, hub);
    CHECK(nlohmann::json::parse(endpoint.Call("list", "{}")).at("sessions").size() == 2);
    CHECK_THROWS_AS(endpoint.Call("nope", "{}"), plugins::PluginRefusal);
    // The service's own reason reaches the caller verbatim.
    CHECK_THROWS_WITH(endpoint.Call("nope", "{}"),
                      rpc.Handle("nope", "{}").error);
    CHECK_FALSE(endpoint.Subscribe("other", "{}", std::make_shared<RecordingSink>()));
}

TEST_CASE("the observer feeds the index and pushes each change to subscribers", "[tasks]") {
    TaskIndex index;
    tasks::TasksHub hub(index, 10ms, 1ms);
    tasks::TasksRpcService rpc(index);
    tasks::TasksEndpoint endpoint(rpc, hub);
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(endpoint.Subscribe("changes", "{}", sink));

    {
        tasks::TaskWaiters waiters;
        tasks::TasksObserver observer(index, hub, waiters);
        observer.OnBackgroundTask(Info("s1"), Event("bg-1", State::kStarted));
        REQUIRE(WaitFor([&] { return sink->TaskPushes().size() == 1; }));
        auto push = sink->TaskPushes().back();
        CHECK(push.at("session_id") == "s1");
        REQUIRE(push.at("tasks").size() == 1);
        CHECK(push.at("tasks")[0].at("state") == "running");

        // No change, no push.
        observer.OnBackgroundTask(Info("s1"), Event("bg-1", State::kStarted));
        observer.OnBackgroundTask(Info("s1"), Event("bg-1", State::kCompleted));
        REQUIRE(WaitFor([&] { return sink->TaskPushes().size() == 2; }));
        CHECK(sink->TaskPushes().back().at("tasks")[0].at("state") == "completed");

        // Session end: the records go, and the push says so (empty = none).
        observer.OnSessionEnded(Info("s1"));
        REQUIRE(WaitFor([&] { return sink->TaskPushes().size() == 3; }));
        CHECK(sink->TaskPushes().back().at("tasks").empty());
        CHECK(index.List("s1").empty());

        // Ending a session that had no tasks pushes nothing.
        observer.OnSessionEnded(Info("s2"));
        std::this_thread::sleep_for(30ms);
        CHECK(sink->TaskPushes().size() == 3);
    }
    // The observer's destructor shut the hub down: later subscribers are dropped.
    auto late = std::make_shared<RecordingSink>();
    CHECK_FALSE(hub.AddSink(late));  // refused, so a Subscribe says so
    CHECK_FALSE(endpoint.Subscribe("changes", "{}", std::make_shared<RecordingSink>()));
    hub.MarkDirty("s1");
    std::this_thread::sleep_for(30ms);
    CHECK(late->TaskPushes().empty());
}

TEST_CASE("/tasks opens the panel and lists the session's tasks", "[tasks]") {
    TaskIndex index;
    testing::CommandFixture fixture;  // its session is "s1"
    fixture.registry.Register(std::make_unique<tasks::TasksCommand>(index));

    auto result = fixture.Run("tasks");
    CHECK(result.status == commands::CommandResult::Status::kOk);
    CHECK(result.message == "no background tasks in this session");
    CHECK(result.display == commands::CommandDisplay::kView);
    CHECK(result.view_hint == "tasks.panel");

    index.Apply("s1", Event("bg-1", State::kStarted, "bash", "sleep 100"));
    index.Apply("s1", Event("py-2", State::kTimedOut, "python_exec", "loop()"));
    index.Apply("s2", Event("bg-3", State::kStarted));
    result = fixture.Run("tasks");
    CHECK(result.message.find("bg-1  running") != std::string::npos);
    CHECK(result.message.find("sleep 100") != std::string::npos);
    CHECK(result.message.find("py-2  timed_out") != std::string::npos);
    CHECK(result.message.find("python_exec") != std::string::npos);
    CHECK(result.message.find("bg-3") == std::string::npos);  // another session's

    // Regression: the raw label went out, so a multi-line or long command
    // broke the one-row-a-task listing.
    index.Apply("s1", Event("bg-4", State::kStarted, "bash", "for f in *; do\n  echo $f\ndone"));
    index.Apply("s1", Event("bg-5", State::kStarted, "bash", std::string(200, 'x')));
    result = fixture.Run("tasks");
    CHECK(result.message.find("for f in *; do...\n") != std::string::npos);
    CHECK(result.message.find("echo $f") == std::string::npos);
    CHECK(result.message.find(std::string(tasks::kWaitLabelChars, 'x') + "...\n") !=
          std::string::npos);
    CHECK(result.message.find(std::string(tasks::kWaitLabelChars + 1, 'x')) == std::string::npos);

    // The cut itself: the first line with something on it, controls folded,
    // "..." only when something was left out.
    CHECK(tasks::LabelLine("make test\n") == "make test");
    CHECK(tasks::LabelLine("\n\n  make test") == "make test");
    CHECK(tasks::LabelLine("a\rb\x1b[2Jc") == "a b [2Jc");
    CHECK(tasks::LabelLine(std::string(tasks::kWaitLabelChars, 'y')) ==
          std::string(tasks::kWaitLabelChars, 'y'));
    CHECK(tasks::LabelLine("") == "");

    // Read-only: it answers while a turn is in flight.
    CHECK(fixture.Run("tasks", {}, /*busy=*/true).status == commands::CommandResult::Status::kOk);
}

// --- wait_tasks ------------------------------------------------------------------

namespace {

// The plugin's half wired the way the host wires it: events through the
// observer (index + waiter wakeups), results staged in a real InjectionQueue
// and claimed through ToolContext::claim_task_result -- the session's queue
// and the core seam, without a session around them.
struct WaitFixture {
    WaitFixture() : hub(index, 10ms, 1ms), observer(index, hub, waiters) {}

    tools::ToolContext Context() {
        tools::ToolContext ctx(common::DefaultLogger());
        ctx.session_id = "s1";
        ctx.cancel_token = token;
        ctx.claim_task_result = [queue = queue](const std::string& tool_use_id)
            -> std::optional<std::string> {
            auto claimed = queue->ClaimTaskResult(tool_use_id);
            if (!claimed) return std::nullopt;
            return llm::TextOf(*claimed);
        };
        return ctx;
    }

    void Start(const std::string& id, const std::string& command = "make") {
        observer.OnBackgroundTask(Info("s1"), Event(id, State::kStarted, "bash", command));
    }
    // The producer's order (sidecar::TaskRegistry::Finish): the staged
    // result, then the terminal event.
    void Finish(const std::string& id, const std::string& output, State state = State::kCompleted) {
        Stage(id, output);
        observer.OnBackgroundTask(Info("s1"), Event(id, state));
    }
    // Often on a Later thread: a refusal is recorded and checked on the
    // test's own thread, at the fixture's end -- no assertion off it.
    void Stage(const std::string& id, const std::string& output) {
        if (!queue->Push(llm::MakeTaskResultMessage("call-" + id, false, output))) {
            stage_refused = true;
        }
    }
    std::atomic<bool> stage_refused{false};
    ~WaitFixture() { CHECK_FALSE(stage_refused.load()); }

    tools::ToolResult Wait(nlohmann::json input) {
        auto ctx = Context();
        return tool->execute(input, ctx);
    }
    // wait_task, for one task.
    tools::ToolResult WaitOne(nlohmann::json input) {
        auto ctx = Context();
        return one->execute(input, ctx);
    }

    // What is still staged, in order (drains the queue).
    std::vector<std::string> Staged() {
        std::vector<std::string> out;
        queue->DrainAll([&](llm::Message message) { out.push_back(llm::TextOf(message)); });
        return out;
    }

    TaskIndex index;
    tasks::TasksHub hub;
    tasks::TaskWaiters waiters;
    tasks::TasksObserver observer;
    std::shared_ptr<agent::InjectionQueue> queue = std::make_shared<agent::InjectionQueue>();
    tools::CancelTokenPtr token = std::make_shared<tools::CancelToken>();
    std::unique_ptr<tools::Tool> tool = tasks::MakeWaitTasksTool(index, waiters);
    std::unique_ptr<tools::Tool> one = tasks::MakeWaitTaskTool(index, waiters);
};

// Runs `work` on another thread after `delay`, joined at scope exit.
struct Later {
    Later(std::chrono::milliseconds delay, std::function<void()> work)
        : thread([delay, work = std::move(work)] {
              std::this_thread::sleep_for(delay);
              work();
          }) {}
    ~Later() { thread.join(); }
    std::thread thread;
};

}  // namespace

TEST_CASE("wait_tasks all returns every result once none is left running", "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1", "sleep 1; echo one");
    fixture.Start("bg-2");
    tools::ToolResult result;
    {
        Later finish(50ms, [&] {
            fixture.Finish("bg-1", "one");
            std::this_thread::sleep_for(30ms);
            fixture.Finish("bg-2", "two", State::kFailed);
        });
        result = fixture.Wait({{"until", "all"}});
    }
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("2 tasks finished") != std::string::npos);
    CHECK(result.content_text.find("bg-1 (bash, completed): sleep 1; echo one") !=
          std::string::npos);
    CHECK(result.content_text.find("<task-result tool_use_id=\"call-bg-1\" status=\"ok\">\none") !=
          std::string::npos);
    CHECK(result.content_text.find("bg-2 (bash, failed)") != std::string::npos);
    CHECK(result.content_text.find("None left running.") != std::string::npos);
    // Taken out of the queue: delivered here, never again (and no wake).
    CHECK(fixture.Staged().empty());
}

TEST_CASE("wait_tasks any returns at the first finish and names what still runs",
          "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.Start("bg-2", "npm run dev");
    tools::ToolResult result;
    {
        Later finish(50ms, [&] { fixture.Finish("bg-1", "one"); });
        result = fixture.Wait({{"until", "any"}});
    }
    CHECK(result.content_text.find("1 task finished") != std::string::npos);
    CHECK(result.content_text.find("one") != std::string::npos);
    CHECK(result.content_text.find("Still running:\n- bg-2 (bash): npm run dev") !=
          std::string::npos);
    CHECK(fixture.Staged().empty());
}

TEST_CASE("wait_task waits for that task and leaves the others' results staged",
          "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.Start("bg-2");
    tools::ToolResult result;
    {
        Later finish(30ms, [&] {
            fixture.Finish("bg-1", "first");
            std::this_thread::sleep_for(60ms);
            fixture.Finish("bg-2", "second");
        });
        result = fixture.WaitOne({{"task_id", "bg-2"}});
    }
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("second") != std::string::npos);
    CHECK(result.content_text.find("first") == std::string::npos);
    const auto staged = fixture.Staged();
    REQUIRE(staged.size() == 1);
    CHECK(staged[0].find("call-bg-1") != std::string::npos);
}

TEST_CASE("wait_tasks returns an already finished task's staged result at once",
          "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.Finish("bg-1", "done before the call");
    const auto started = std::chrono::steady_clock::now();
    const auto result = fixture.WaitOne({{"task_id", "bg-1"}});
    CHECK(std::chrono::steady_clock::now() - started < 200ms);
    CHECK(result.content_text.find("done before the call") != std::string::npos);

    // A second wait for it: the result is gone, and the call says why.
    const auto again = fixture.WaitOne({{"task_id", "bg-1"}});
    CHECK_FALSE(again.is_error);
    CHECK(again.content_text.find("already delivered by an earlier wait") != std::string::npos);
}

TEST_CASE("wait_tasks reports a result a turn boundary already delivered", "[tasks][wait]") {
    // The index saw the end and nothing is staged: a producer stages before
    // it reports the end, so the flush took it -- no retry, no wait.
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.observer.OnBackgroundTask(Info("s1"), Event("bg-1", State::kCompleted));
    const auto started = std::chrono::steady_clock::now();
    const auto result = fixture.WaitOne({{"task_id", "bg-1"}});
    CHECK(std::chrono::steady_clock::now() - started < 200ms);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find(
              "it comes as the <task-result tool_use_id=\"call-bg-1\"> message") !=
          std::string::npos);
    // Under all/any such a task is simply not pending.
    CHECK(fixture.Wait({{"until", "all"}}).content_text.starts_with("Nothing pending"));
}

TEST_CASE("wait_tasks claims a result staged before its task's end is seen",
          "[tasks][wait]") {
    // The producer stages, then reports the end: the wait sees the task
    // running until then, and claims the result the moment it ends.
    WaitFixture fixture;
    fixture.Start("bg-1");
    tools::ToolResult result;
    {
        Later finish(30ms, [&] {
            fixture.Stage("bg-1", "staged first");
            std::this_thread::sleep_for(80ms);
            fixture.observer.OnBackgroundTask(Info("s1"), Event("bg-1", State::kCompleted));
        });
        result = fixture.Wait({{"until", "all"}});
    }
    CHECK(result.content_text.find("staged first") != std::string::npos);
    CHECK(fixture.Staged().empty());
}

TEST_CASE("wait_tasks names the running ids for an unknown task", "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1", "sleep 100");
    const auto result = fixture.WaitOne({{"task_id", "bg-9"}});
    CHECK(result.is_error);
    CHECK(result.content_text.find("no background task \"bg-9\"") != std::string::npos);
    CHECK(result.content_text.find("- bg-1 (bash): sleep 100") != std::string::npos);
}

TEST_CASE("wait_tasks returns at once with nothing pending", "[tasks][wait]") {
    WaitFixture fixture;
    const auto started = std::chrono::steady_clock::now();
    const auto result = fixture.Wait({{"until", "all"}});
    // Only the index-settle window: no timeout is waited out.
    CHECK(std::chrono::steady_clock::now() - started < tasks::kIndexSettle + 500ms);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.starts_with("Nothing pending"));
}

TEST_CASE("wait_tasks sees a task the index learns of during its settle window",
          "[tasks][wait]") {
    // The index is fed asynchronously: a task started a moment before the
    // call may land a little after it.
    WaitFixture fixture;
    tools::ToolResult result;
    {
        Later late(50ms, [&] {
            fixture.Start("bg-1");
            fixture.Finish("bg-1", "it ran");
        });
        result = fixture.Wait({{"until", "all"}});
    }
    CHECK(result.content_text.find("it ran") != std::string::npos);
}

TEST_CASE("wait_tasks: another session's task events do not answer the wait",
          "[tasks][wait][regression]") {
    // Waiters are woken per session now. What this pins: the filter still
    // wakes the caller for its own task (the fixture's token has no poll
    // backstop, so a filter that dropped it would run out the 10 s), and s2's
    // start, end and session end neither answer the wait nor reach its
    // result. That s2's events no longer wake s1 at all is a wakeup count,
    // which nothing outside TaskWaiters can observe.
    WaitFixture fixture;
    fixture.Start("bg-1");
    tools::ToolResult result;
    {
        Later events(30ms, [&] {
            fixture.observer.OnBackgroundTask(Info("s2"),
                                              Event("bg-9", State::kStarted, "bash", "other"));
            fixture.observer.OnBackgroundTask(Info("s2"), Event("bg-9", State::kCompleted));
            fixture.observer.OnSessionEnded(Info("s2"));
            std::this_thread::sleep_for(30ms);
            fixture.Finish("bg-1", "mine");
        });
        result = fixture.Wait({{"until", "all"}, {"wait_s", 10}});
    }
    INFO(result.content_text);
    CHECK(result.content_text.find("mine") != std::string::npos);
    CHECK(result.content_text.find("bg-9") == std::string::npos);
    CHECK(result.content_text.find("Timed out") == std::string::npos);
}

TEST_CASE("wait_tasks with wait_s 0 still lets the index catch up", "[tasks][wait][regression]") {
    // The settle grace was cut by the deadline: wait_s 0 answered "Nothing
    // pending" while the task's start was still on its way to the index.
    WaitFixture fixture;
    tools::ToolResult result;
    {
        Later late(50ms, [&] {
            fixture.Start("bg-1");
            fixture.Finish("bg-1", "it ran");
        });
        result = fixture.Wait({{"until", "all"}, {"wait_s", 0}});
    }
    // Seen either finished or, woken between its start and its end, still
    // running (wait_s 0 waits for no running task) -- never "nothing pending".
    INFO(result.content_text);
    CHECK_FALSE(result.content_text.starts_with("Nothing pending"));
    CHECK(result.content_text.find("bg-1") != std::string::npos);
}

TEST_CASE("wait_tasks times out with what finished and what still runs", "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.Start("bg-2", "tail -f log");
    tools::ToolResult result;
    const auto started = std::chrono::steady_clock::now();
    {
        Later finish(30ms, [&] { fixture.Finish("bg-1", "one"); });
        result = fixture.Wait({{"until", "all"}, {"wait_s", 0.3}});
    }
    const auto waited = std::chrono::steady_clock::now() - started;
    CHECK(waited >= 300ms);
    CHECK(waited < 2s);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("1 task finished") != std::string::npos);
    CHECK(result.content_text.find("one") != std::string::npos);
    CHECK(result.content_text.find("Timed out after") != std::string::npos);
    CHECK(result.content_text.find("- bg-2 (bash): tail -f log") != std::string::npos);
    CHECK(fixture.Staged().empty());
}

TEST_CASE("wait_tasks with no time left names no running task when none runs",
          "[tasks][wait]") {
    // A task seen ending with nothing staged (its result was delivered, or
    // refused): wait_s 0 ran out on a staging grace, and the reply said
    // "Still running:" over an empty list. Nothing is owed now: no wait.
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.observer.OnBackgroundTask(Info("s1"), Event("bg-1", State::kCompleted));
    const auto result = fixture.Wait({{"until", "all"}, {"wait_s", 0}});
    INFO(result.content_text);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.starts_with("Nothing pending"));
    CHECK(result.content_text.find("Still running") == std::string::npos);
}

TEST_CASE("wait_tasks ends promptly on turn cancel", "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1");
    tools::ToolResult result;
    const auto started = std::chrono::steady_clock::now();
    {
        Later cancel(50ms, [&] { fixture.token->Cancel(); });
        result = fixture.Wait({{"until", "all"}, {"wait_s", 60}});
    }
    CHECK(std::chrono::steady_clock::now() - started < 1s);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("Wait cancelled. Still running:\n- bg-1") !=
          std::string::npos);
}

TEST_CASE("wait_tasks and wait_task validate their input", "[tasks][wait]") {
    WaitFixture fixture;
    // Every field the operation needs is required.
    CHECK(fixture.Wait(nlohmann::json::object()).is_error);
    CHECK(fixture.Wait({{"until", "some"}}).is_error);
    CHECK(fixture.Wait({{"until", 3}}).is_error);
    CHECK(fixture.Wait({{"until", "all"}, {"wait_s", -1}}).is_error);
    CHECK(fixture.Wait({{"until", "all"}, {"wait_s", "soon"}}).is_error);
    CHECK(fixture.WaitOne(nlohmann::json::object()).is_error);
    CHECK(fixture.WaitOne({{"task_id", ""}}).is_error);
    CHECK(fixture.WaitOne({{"task_id", 3}}).is_error);
    CHECK(fixture.WaitOne({{"task_id", "bg-1"}, {"wait_s", -1}}).is_error);
}

TEST_CASE("wait_tasks and wait_task each require what their operation needs",
          "[tasks][wait]") {
    WaitFixture fixture;
    const auto& all = fixture.tool->spec().definition;
    const auto& one = fixture.one->spec().definition;
    CHECK(all.name == "wait_tasks");
    CHECK(one.name == "wait_task");
    CHECK(all.input_schema["required"] == nlohmann::json{"until"});
    CHECK(one.input_schema["required"] == nlohmann::json{"task_id"});
    // wait_s names a wait in both: never a kill deadline.
    CHECK(all.input_schema["properties"].contains("wait_s"));
    CHECK(one.input_schema["properties"].contains("wait_s"));
    CHECK_FALSE(all.input_schema["properties"].contains("timeout_s"));
    CHECK(all.description.find("{tool:wait_task}") != std::string::npos);
}

TEST_CASE("wait_tasks without a claim seam leaves results to arrive on their own",
          "[tasks][wait]") {
    WaitFixture fixture;
    fixture.Start("bg-1");
    fixture.Finish("bg-1", "one");
    auto ctx = fixture.Context();
    ctx.claim_task_result = nullptr;
    const auto result = fixture.one->execute({{"task_id", "bg-1"}}, ctx);
    CHECK(result.content_text.find("arrives as a <task-result> message") != std::string::npos);
    CHECK(fixture.Staged().size() == 1);
}

TEST_CASE("a label that is not UTF-8 is listed and pushed, replaced", "[tasks]") {
    TaskIndex index;
    // A bash command is the label verbatim: here a lone continuation byte.
    index.Apply("s1", Event("a", State::kStarted, "bash", "echo \x80"));
    tasks::TasksRpcService rpc(index);
    const auto reply = rpc.Handle("list", "");
    REQUIRE(reply.ok);
    CHECK(nlohmann::json::parse(reply.payload).at("sessions").size() == 1);

    tasks::TasksHub hub(index, 10ms, 1ms);
    auto sink = std::make_shared<RecordingSink>();
    hub.AddSink(sink);
    hub.MarkDirty("s1");
    REQUIRE(WaitFor([&] { return sink->TaskPushes().size() == 1; }));
    CHECK(sink->TaskPushes().back().at("tasks").size() == 1);
}

TEST_CASE("a deleted session's tasks leave the index though its end was never seen",
          "[tasks]") {
    TaskIndex index;
    tasks::TasksHub hub(index, 10ms, 1ms);
    tasks::TaskWaiters waiters;
    tasks::TasksObserver observer(index, hub, waiters);
    observer.OnBackgroundTask(Info("s1"), Event("a", State::kStarted));
    REQUIRE(index.SessionIds() == std::vector<std::string>{"s1"});
    observer.OnSessionDeleted("s1");
    CHECK(index.SessionIds().empty());
}

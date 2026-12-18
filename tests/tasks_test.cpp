// Tests for the tasks server plugin's logic: the index folded from
// OnBackgroundTask events, the RPC/endpoint, the push hub, the observer, and
// /tasks. plugin.cpp (the extern "C" entry points) stays out, like every
// other bundled plugin.

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "task_index.hpp"
#include "tasks_command.hpp"
#include "tasks_endpoint.hpp"
#include "tasks_hub.hpp"
#include "tasks_observer.hpp"
#include "tasks_rpc_service.hpp"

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

    // The endpoint is the same method; a refusal throws (INTERNAL on the wire).
    tasks::TasksHub hub(index, 10ms, 1ms);
    tasks::TasksEndpoint endpoint(rpc, hub);
    CHECK(nlohmann::json::parse(endpoint.Call("list", "{}")).at("sessions").size() == 2);
    CHECK_THROWS(endpoint.Call("nope", "{}"));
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
        tasks::TasksObserver observer(index, hub);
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
    hub.AddSink(late);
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

    // Read-only: it answers while a turn is in flight.
    CHECK(fixture.Run("tasks", {}, /*busy=*/true).status == commands::CommandResult::Status::kOk);
}

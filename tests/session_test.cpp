#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "deadline.hpp"
#include "fakes.hpp"
#include "session_events.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/provider_resolver.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/rpc/stream_attachment.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/queue_policy.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/rpc/event_translator.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/rpc/transport_channels.hpp"
#include "minimal/tools/permission_advisor.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/testing/temp_dir.hpp"

#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// A session is a live object with a worker thread, so every test needs the same
// scaffolding. Bundled rather than repeated, and destroyed in one place -- the
// Session must be torn down before the registries it borrows.
struct SessionFixture {
    explicit SessionFixture(std::filesystem::path root = std::filesystem::temp_directory_path())
        : project_root(std::move(root)), observers(common::DefaultLogger()) {
        preset.name = "test";
        preset.run_mode = tools::PermissionRunMode::Normal;
    }

    // Built last, so callers can script the provider and register tools first.
    void Start(std::string session_id = "sess-1") {
        // Every tool registered by now, as a resolved preset lists each.
        if (preset.tools.empty()) preset.tools = tools_registry.PermissionKeys();
        auto owned_provider = std::make_unique<testing::FakeLlmProvider>();
        provider = owned_provider.get();
        for (auto& step : scripted) {
            owned_provider->PushResponse(step.first, step.second);
        }

        // The fake store, not SqliteHistoryStore: these tests are about the
        // three-thread topology and the turn lifecycle, and a database would add
        // a file, a schema and DB-minted ids to every one of them without
        // testing anything they are about. Persistence through a live session is
        // covered against the real store in session_service_test.cpp.
        auto owned_store = std::make_unique<testing::InMemoryHistoryStore>();
        store = owned_store.get();

        agent::SessionParams params;
        params.session_id = std::move(session_id);
        params.launched_by_session_id = parent_session_id;
        params.depth = parent_session_id.empty() ? 0 : 1;
        params.name = "test session";
        params.agent_preset = "test";
        params.project_root = project_root;
        params.permission_checker = std::move(injected_checker);
        params.advisor_cancel_source = injected_cancel_source;
        params.transport = injected_transport;
        params.on_turn_finished = on_turn_finished;
        params.wake_on_injection = wake_on_injection;
        params.pause_auto_resume_on_submit = pause_auto_resume_on_submit;
        // A preset registry turns the per-turn /agent borrow path on; tests
        // that only run plain turns leave it null and never touch it.
        params.environment.presets = preset_registry;
        params.environment.provider_resolver = provider_resolver;
        // Builds whatever the test did not inject above: a real transport
        // (unless one already came from rpc::ApplyPermissionAdvisor), the
        // default WirePermissionChecker (unless a fake/advised one was
        // injected), and always the WireConfirmationBroker -- the same
        // funnel SessionRegistry::CreateResolved runs for every production
        // session.
        rpc::FinishSessionWiring(params);
        if (after_wiring) after_wiring(params);

        // Every registered tool the test gave no rule of its own is allowed:
        // resolved here, after registration, since a tool without a rule asks.
        // A test that wants a prompt writes an Ask rule for that tool.
        for (auto& [key, rule] : testing::AllowAllPolicy(tools_registry).tools) {
            preset.permission_mode.tools.try_emplace(key, std::move(rule));
        }
        session = std::make_shared<agent::Session>(
            std::move(params), preset, std::move(owned_provider), std::move(owned_store),
            tools_registry, loop_config, observers, common::DefaultLogger());
        if (attach_stream) stream = std::make_unique<testing::SessionStream>(session);
    }

    void Script(llm::ChatResponse response, std::vector<llm::StreamEvent> events = {}) {
        scripted.emplace_back(std::move(response), std::move(events));
    }

    // Injected through SessionParams::permission_checker -- the seam an advised
    // (or test) checker crosses. Null keeps the wire default.
    std::unique_ptr<tools::PermissionChecker> injected_checker;
    // Set alongside an injected AdvisedPermissionChecker: the Session keeps
    // this holder and moves it in Cancel()/Terminate() and at every pop.
    std::shared_ptr<tools::AdvisorCancelSource> injected_cancel_source;
    // A transport the test built itself -- the one an advised composition
    // (FinishSessionWiring with selected_advisor) already made, so checker and
    // session publish through the SAME transport, or a decorated one. Null
    // keeps FinishSessionWiring's own default (a fresh transport).
    std::shared_ptr<agent::SessionTransport> injected_transport;
    // Runs after the wiring, on the finished params: where a test wraps the
    // transport the wiring built (a decorator). The fixture's stream reaches
    // the concrete transport, so such a test sets attach_stream false and
    // reads its decorator instead of DrainQueue.
    std::function<void(agent::SessionParams&)> after_wiring;
    bool attach_stream = true;

    // Drains everything currently queued for the fixture's subscriber. The
    // writer thread's job, done inline.
    std::vector<v1::ServerEvent> DrainQueue() { return stream->Drain(); }

    ~SessionFixture() {
        // The stream unsubscribes first (declared after session, destroyed
        // before it), then Terminate closes whatever remains.
        stream.reset();
        if (session) session->Terminate();
    }

    std::filesystem::path project_root;
    agent::AgentPreset preset;
    agent::LoopConfig loop_config;
    tools::ToolRegistry tools_registry;
    agent::SessionObserverRegistry observers;
    std::vector<std::pair<llm::ChatResponse, std::vector<llm::StreamEvent>>> scripted;
    // Subagent plumbing, forwarded to SessionParams at Start().
    std::function<void(const agent::TurnResult&)> on_turn_finished;
    std::string parent_session_id;  // set: the session is a child
    // Optional preset registry for the per-turn borrow path; must outlive the
    // session (declare it in the test, before Start()).
    const agent::AgentPresetRegistry* preset_registry = nullptr;
    // Optional resolver for the provider-switch paths (/model, /agent,
    // per-turn overrides); must outlive the session (declare in the test,
    // before Start()).
    agent::ProviderResolver* provider_resolver = nullptr;
    // The idle-wake setting: an out-of-band injection on an IDLE session runs a
    // seedless turn (the injected messages are the user content).
    bool wake_on_injection = false;
    // The auto-resume setting: a turn submitted while paused clears the flag.
    // Off in the hold tests so a submission is provably held.
    bool pause_auto_resume_on_submit = true;
    testing::FakeLlmProvider* provider = nullptr;
    testing::InMemoryHistoryStore* store = nullptr;  // owned by the session
    std::shared_ptr<agent::Session> session;
    // Declared AFTER session so it is destroyed first and unsubscribes before
    // the session dies. The stream also OWNS a shared_ptr to the session, so
    // a test that resets fixture.session mid-case cannot dangle the stream.
    std::unique_ptr<testing::SessionStream> stream;
};

// Drains until a PermissionRequest shows up, returning its request_id. The
// worker is parked on that prompt by the time this returns, which is the state
// the caller wants to act on -- so this is a rendezvous, not just a search.
std::optional<std::string> WaitForPermissionRequest(SessionFixture& fixture,
                                                    std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_permission_request()) return event.permission_request().request_id();
        }
        std::this_thread::sleep_for(5ms);
    }
    return std::nullopt;
}

int CountStreamEvents(const std::vector<v1::ServerEvent>& events) {
    int n = 0;
    for (const auto& event : events) {
        if (event.has_stream_event()) ++n;
    }
    return n;
}

bool WaitForCallCount(testing::FakeLlmProvider& provider, std::size_t expected,
                      std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (provider.call_count() < expected && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    return provider.call_count() == expected;
}

}  // namespace


TEST_CASE("a checker injected through SessionParams is honored end to end",
          "[session][advisor]") {
    // The seam the permission advisor composes through: the params producer can
    // hand the session any PermissionChecker, and the session uses it INSTEAD of
    // the wire default. Making the session's checker concrete again fails this
    // test -- the fake would have nowhere to arrive.
    SessionFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.preset.permission_mode = testing::Rules({{"bash", tools::PermissionMode::Ask}});

    auto checker = std::make_unique<testing::AlwaysDenyPermissionChecker>();
    auto* checker_ptr = checker.get();
    fixture.injected_checker = std::move(checker);

    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "ls"}}));
    fixture.Script(testing::TextResponse("I could not run that"));
    fixture.Start();

    fixture.session->SubmitTurn("run it");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(checker_ptr->seen.size() == 1);  // the injected checker decided, not the wire
    CHECK(checker_ptr->seen.front().tool_name == "bash");
    CHECK(tool_ptr->calls.empty());          // deny gates before execution
}

TEST_CASE("a session runs a full turn end to end", "[session]") {
    // The first time the agent loop, the tool executor, a real tool, the event
    // queue and the proto conversion all run together in one process. Every one
    // of those has been unit-tested through fakes; none of them had ever been
    // connected.
    SessionFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("read",
                                                    "file contents");
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));

    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "x.cpp"}}),
                   {llm::TextDeltaEvent{0, "looking"}});
    fixture.Script(testing::TextResponse("here it is"));
    fixture.Start();

    fixture.session->SubmitTurn("read x.cpp");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // Transcript: user -> assistant(tool_use) -> user(tool_result) -> assistant
    const auto& stored = fixture.store->messages;
    REQUIRE(stored.size() == 4);
    CHECK(stored[0].role == llm::Role::User);
    CHECK(stored[1].role == llm::Role::Assistant);
    REQUIRE(tool_ptr->calls.size() == 1);
    CHECK(tool_ptr->calls[0]["path"] == "x.cpp");

    const auto events = fixture.DrainQueue();
    CHECK(CountStreamEvents(events) >= 1);
}

namespace {

// Records what a tool sees on its ToolContext: the deferred-completion channel a
// background task (bash detach, python) schedules its result through.
class InjectionProbeTool : public tools::Tool {
public:
    InjectionProbeTool() {
        spec_.name = "probe";
        spec_.definition.name = "probe";
        spec_.definition.description = "injection probe";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        had_channel = static_cast<bool>(ctx.schedule_injection);
        channel = ctx.schedule_injection;  // a background task keeps this past the call
        lifetime = ctx.session_lifetime;
        output = ctx.emit_output;
        if (ctx.schedule_injection) {
            delivered = ctx.schedule_injection(
                llm::Message{llm::Role::User, {llm::TextBlock{"background result"}}});
        }
        return tools::ToolResult{false, "ok", {}};
    }
    bool had_channel = false;
    bool delivered = false;
    std::function<bool(llm::Message)> channel;
    std::weak_ptr<const void> lifetime;
    std::function<void(std::string_view)> output;

private:
    tools::ToolSpec spec_;
};

}  // namespace

TEST_CASE("a session gives its tools a working deferred-completion channel", "[session]") {
    // Background bash / python refuse to start without ToolContext::schedule_injection
    // ("no deferred-completion channel"), and nothing below the Session wiring tests
    // it: the loop copies SessionContext::injection_sink onto every context, so the
    // Session must set it.
    SessionFixture fixture;
    auto tool = std::make_unique<InjectionProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    fixture.session->SubmitTurn("probe it");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(probe->had_channel);
    CHECK(probe->delivered);
    // The injected result is flushed into the transcript at a turn boundary.
    bool found = false;
    for (const auto& stored : fixture.store->messages) {
        if (llm::TextOf(stored.content) == "background result") found = true;
    }
    CHECK(found);
}

// Stages two task results and an unrelated out-of-band message, then claims
// one result back through ToolContext::claim_task_result -- what wait_tasks
// does with a result it hands to the model inline.
class ClaimProbeTool : public tools::Tool {
public:
    ClaimProbeTool() {
        spec_.name = "claim_probe";
        spec_.definition.name = "claim_probe";
        spec_.definition.description = "claim probe";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        had_claim = static_cast<bool>(ctx.claim_task_result);
        if (!had_claim || !ctx.schedule_injection) return {true, "no seam", {}};
        ctx.schedule_injection(llm::MakeTaskResultMessage("tu-a", false, "result a"));
        ctx.schedule_injection(llm::Message{llm::Role::User, {llm::TextBlock{"unrelated"}}});
        ctx.schedule_injection(llm::MakeTaskResultMessage("tu-b", true, "result b"));
        claimed = ctx.claim_task_result("tu-a");
        claimed_twice = ctx.claim_task_result("tu-a");
        return tools::ToolResult{false, "ok", {}};
    }
    bool had_claim = false;
    std::optional<std::string> claimed, claimed_twice;

private:
    tools::ToolSpec spec_;
};

TEST_CASE("a claimed task result is taken out of the session's injection queue",
          "[session][background]") {
    SessionFixture fixture;
    auto tool = std::make_unique<ClaimProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "claim_probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    fixture.session->SubmitTurn("probe it");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(probe->had_claim);
    REQUIRE(probe->claimed.has_value());
    CHECK(*probe->claimed == "<task-result tool_use_id=\"tu-a\" status=\"ok\">\nresult a\n"
                             "</task-result>");
    CHECK_FALSE(probe->claimed_twice.has_value());
    // The turn boundary flushed the rest, and only the rest.
    std::vector<std::string> injected;
    for (const auto& stored : fixture.store->messages) {
        const auto text = llm::TextOf(stored.content);
        if (text == "unrelated" || text.starts_with(common::kTaskResultTag)) {
            injected.push_back(text);
        }
    }
    REQUIRE(injected.size() == 2);
    CHECK(injected[0] == "unrelated");
    CHECK(injected[1].find("tool_use_id=\"tu-b\"") != std::string::npos);
}

// Starts a background task and keeps its producer's handles, so the test
// plays the watcher: it stages the result, then reports the end, one step at
// a time.
class TaskProbeTool : public tools::Tool {
public:
    TaskProbeTool() {
        spec_.name = "task_probe";
        spec_.definition.name = "task_probe";
        spec_.definition.description = "task probe";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        if (!ctx.emit_task_event || !ctx.schedule_injection) return {true, "no seam", {}};
        emit = ctx.emit_task_event;
        stage = ctx.schedule_injection;
        Report(tools::BackgroundTaskEvent::State::kStarted);
        return tools::ToolResult{false, "started bg-1", {}};
    }
    void Report(tools::BackgroundTaskEvent::State state) const {
        tools::BackgroundTaskEvent event;
        event.task_id = "bg-1";
        event.state = state;
        event.command = "make";
        emit(event);
    }
    std::function<void(const tools::BackgroundTaskEvent&)> emit;
    std::function<bool(llm::Message)> stage;

private:
    tools::ToolSpec spec_;
};

TEST_CASE("a task's staged result keeps the session from idle through the task's end",
          "[session][background][idle]") {
    // A producer stages its result, then reports the end. What a
    // SessionIdleEvent needs -- settled, and no task live -- never holds
    // before the turn the result wakes: until the end the task is live, and
    // from the stage on the result is queued or the worker is running it.
    // (The other order left an instant with the task over and its result
    // nowhere: a `minimal run --until-idle` ended before the woken turn.)
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    auto tool = std::make_unique<TaskProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "task_probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("launched"));
    fixture.Script(testing::TextResponse("woken"));
    fixture.Start();

    fixture.session->SubmitTurn("start it");
    REQUIRE(WaitForCallCount(*fixture.provider, 2));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(probe->emit);
    CHECK(fixture.session->background_tasks_live() == 1);
    CHECK(fixture.session->settled());  // nothing staged: only the live task holds it

    // As the registry reads them: the live count, then settled. Each read
    // that finds both "idle" must already see the woken turn's request.
    const auto reads_idle = [&] {
        return fixture.session->background_tasks_live() == 0 && fixture.session->settled();
    };
    REQUIRE(probe->stage(llm::MakeTaskResultMessage("call-1", false, "built")));
    CHECK_FALSE(reads_idle());  // the task is still live
    probe->Report(tools::BackgroundTaskEvent::State::kCompleted);
    CHECK(fixture.session->background_tasks_live() == 0);
    if (reads_idle()) CHECK(fixture.provider->call_count() == 3);

    REQUIRE(WaitForCallCount(*fixture.provider, 3));
    CHECK(testing::WaitForDeadline(5s, reads_idle));
}

TEST_CASE("a task that ends with no result settles the session at once",
          "[session][background][idle]") {
    // A producer whose result was refused (a full queue, a throw) still
    // reports the end: nothing is owed, so nothing holds the session.
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    auto tool = std::make_unique<TaskProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "task_probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("launched"));
    fixture.Start();

    fixture.session->SubmitTurn("start it");
    REQUIRE(WaitForCallCount(*fixture.provider, 2));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(probe->emit);
    probe->Report(tools::BackgroundTaskEvent::State::kFailed);
    CHECK(fixture.session->background_tasks_live() == 0);
    CHECK(fixture.session->settled());
    CHECK(fixture.provider->call_count() == 2);
}

TEST_CASE("session_lifetime expires at Terminate even while a tool holds its sinks",
          "[session]") {
    // A background watcher keeps schedule_injection (and the task-event and
    // output sinks) past the call. Those hold the session's channels block, so
    // session_lifetime -- the watcher's ONLY death signal -- must not be tied
    // to it, or background work is never killed when the session ends.
    SessionFixture fixture;
    auto tool = std::make_unique<InjectionProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();
    fixture.session->SubmitTurn("probe it");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(probe->channel);
    CHECK_FALSE(probe->lifetime.expired());
    fixture.session->Terminate();
    CHECK(probe->lifetime.expired());
    CHECK_FALSE(probe->channel(llm::Message{llm::Role::User, {llm::TextBlock{"late"}}}));
    // The output sink outlives the session too (it must not reach into the
    // destroyed loop): calling it after the session is gone is safe.
    fixture.session.reset();
    if (probe->output) probe->output("late output");
}

TEST_CASE("a stream attachment pairs subscribe/notify with unsubscribe/notify",
          "[session][stream_attachment]") {
    // The fixture already holds one subscriber (its own queue reader), so counts are
    // relative to that baseline.
    SessionFixture fixture;
    fixture.Start();
    agent::Session& session = *fixture.session;

    rpc::StreamAttachment first(session);
    const std::size_t baseline = first.SubscriberCount();
    CHECK(session.ever_attached());
    {
        rpc::StreamAttachment second(session);
        CHECK(first.SubscriberCount() == baseline + 1);
    }  // destruction detaches exactly this stream
    CHECK(first.SubscriberCount() == baseline);
    CHECK(session.has_subscribers());

    first.Detach();
    first.Detach();  // idempotent: no second Unsubscribe / NotifyDetached to underflow a count
    rpc::StreamAttachment third(session);
    CHECK(third.SubscriberCount() == baseline);  // `first` really left, once
}

TEST_CASE("a stream attachment delivers what is published to it", "[session][stream_attachment]") {
    SessionFixture fixture;
    fixture.Start();
    rpc::StreamAttachment attachment(*fixture.session);

    v1::ServerEvent event;
    event.set_session_id(fixture.session->info().session_id);
    event.mutable_session_metadata()->set_name("targeted");
    REQUIRE(attachment.PublishTo(event));
    // A later subscriber is told it missed earlier events (resync) before anything
    // targeted at it; skip that notice and find ours.
    bool found = false;
    for (int i = 0; i < 4 && !found; ++i) {
        const auto popped = attachment.Pop();
        REQUIRE(popped.has_value());
        found = popped->has_session_metadata() && popped->session_metadata().name() == "targeted";
    }
    CHECK(found);
    // A turn edge is never targeted: it would skip the broadcaster's turn
    // tracking (event_broadcaster.hpp).
    v1::ServerEvent ended;
    ended.mutable_session_ended();
    CHECK_FALSE(attachment.PublishTo(ended));

    attachment.Detach();
    CHECK_FALSE(attachment.PublishTo(event));  // the stream's queue is closed
}

TEST_CASE("a background result landing on an idle session wakes it (wake_on_injection)",
          "[session]") {
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    auto tool = std::make_unique<InjectionProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("first turn done"));
    fixture.Script(testing::TextResponse("woken by the background result"));
    fixture.Start();

    fixture.session->SubmitTurn("start a task");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(probe->channel);
    const std::size_t calls_before = fixture.provider->call_count();

    // The watcher thread of a background task finishing after the turn ended.
    llm::ToolResultBlock result;
    result.tool_use_id = "bg-1";
    result.content.push_back(llm::TextBlock{"task finished"});
    std::thread watcher([&] {
        probe->channel(llm::Message{llm::Role::User, {std::move(result)}});
    });
    watcher.join();

    // The sink woke the worker: a seedless turn ran and the provider was asked again.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.provider->call_count() == calls_before &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    CHECK(fixture.provider->call_count() > calls_before);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
}

TEST_CASE("every turn is bracketed by TurnStarted and TurnCompleted, wake turns too",
          "[session]") {
    // A client attached mid-turn, or watching a wake turn's prefill, reads
    // "a turn is running" from TurnStarted (and the resync notice the
    // broadcaster stamps from it); a wake turn without one read idle --
    // "stopped" -- until its first delta.
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    auto tool = std::make_unique<InjectionProbeTool>();
    auto* probe = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "probe", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("first turn done"));
    fixture.Script(testing::TextResponse("woken by the background result"));
    fixture.Start();

    fixture.session->SubmitTurn("start a task");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(probe->channel);
    const std::size_t calls_before = fixture.provider->call_count();
    llm::ToolResultBlock result;
    result.tool_use_id = "bg-1";
    result.content.push_back(llm::TextBlock{"task finished"});
    probe->channel(llm::Message{llm::Role::User, {std::move(result)}});
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.provider->call_count() == calls_before &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(fixture.provider->call_count() > calls_before);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    std::vector<std::uint64_t> started_ids;
    int depth = 0;
    int completed = 0;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_started()) {
            started_ids.push_back(event.turn_started().turn_id());
            CHECK(depth == 0);   // never two open at once
            ++depth;
        } else if (event.has_turn_completed()) {
            CHECK(depth == 1);   // every completion closes a start
            --depth;
            ++completed;
        }
    }
    CHECK(depth == 0);
    CHECK(completed == 2);
    REQUIRE(started_ids.size() == 2);
    CHECK(started_ids[0] != 0);   // the submission's id
    CHECK(started_ids[1] == 0);   // the wake turn: server-started, no id
}

TEST_CASE("tool execution is bracketed by lifecycle events", "[session]") {
    // A client that showed a tool as started must always see it finish, or its
    // running-tools panel accumulates entries that never clear.
    SessionFixture fixture;
    fixture.tools_registry.Register(
        std::make_unique<testing::FakeTool>("read", "ok"));
    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "x.cpp"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    std::vector<bool> started_flags;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_tool_execution()) {
            CHECK(event.tool_execution().tool_name() == "read");
            CHECK(event.tool_execution().tool_use_id() == "call-1");
            started_flags.push_back(event.tool_execution().started());
        }
    }
    REQUIRE(started_flags.size() == 2);
    CHECK(started_flags[0]);
    CHECK_FALSE(started_flags[1]);
}

TEST_CASE("a failing tool still reports finished", "[session]") {
    SessionFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("read", "boom");
    tool->set_is_error(true);
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "read"));
    fixture.Script(testing::TextResponse("recovered"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    bool saw_error_finish = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_tool_execution() && !event.tool_execution().started()) {
            saw_error_finish = event.tool_execution().is_error();
        }
    }
    CHECK(saw_error_finish);
}

TEST_CASE("a turn that fails mid-loop reports the rounds it billed to observers",
          "[session][usage]") {
    // The cost ledger's blind spot: a rate limit after N billed rounds
    // reached observers as an all-zero, model-less turn, so the most
    // expensive failures priced at $0. The summary must carry the N rounds'
    // sum, flagged as a lower bound -- and still read as a failure.
    struct Recorder : agent::SessionObserver {
        std::mutex mu;
        std::vector<agent::TurnSummary> summaries;
        void OnTurnCompleted(const agent::SessionInfo&,
                             const agent::TurnSummary& summary) override {
            const std::lock_guard<std::mutex> lock(mu);
            summaries.push_back(summary);
        }
    };
    // Each of ExecuteTurn's three catches takes the hand-over.
    enum class Failure { kLlmError, kStdException, kNonStandard };
    const Failure failure =
        GENERATE(Failure::kLlmError, Failure::kStdException, Failure::kNonStandard);

    SessionFixture fixture;
    fixture.preset.provider.model_name = "priced-model";
    fixture.preset.model_ref = common::ModelRef{"cloud", "priced-model"};
    fixture.preset.provider.base_url = "https://api.openai.com/v1";
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("read", "ok"));
    llm::ChatResponse round1 = testing::ToolUseResponse("call-1", "read");
    round1.usage = llm::Usage{1000, 10, 0, 0};
    llm::ChatResponse round2 = testing::ToolUseResponse("call-2", "read");
    round2.usage = llm::Usage{2000, 20, 0, 0};
    fixture.Script(round1);
    fixture.Script(round2);
    auto recorder = std::make_shared<Recorder>();
    fixture.observers.Register(recorder);
    // The blocking parent's promise sees the same billing as the observers.
    std::mutex finished_mu;
    std::optional<agent::TurnResult> finished;
    fixture.on_turn_finished = [&](const agent::TurnResult& result) {
        const std::lock_guard<std::mutex> lock(finished_mu);
        finished = result;
    };
    fixture.Start();
    switch (failure) {
        case Failure::kLlmError:
            fixture.provider->PushError(llm::LlmError(llm::LlmErrorCategory::AuthError,
                                                      "Monthly cost quota exceeded", 403));
            break;
        case Failure::kStdException:
            fixture.provider->PushResponseDuring(testing::TextResponse("never"), [] {
                throw std::runtime_error("transport blew up");
            });
            break;
        case Failure::kNonStandard:
            fixture.provider->PushResponseDuring(testing::TextResponse("never"),
                                                 [] { throw 42; });
            break;
    }

    fixture.session->SubmitSeededTurn("go", "the-launcher");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    fixture.observers.WaitForIdleForTesting();

    std::string waiter_model;
    {
        const std::lock_guard<std::mutex> lock(finished_mu);
        REQUIRE(finished.has_value());
        waiter_model = finished->model;
        CHECK(finished->turn_usage.input_tokens == 3000);
        CHECK_FALSE(finished->turn_usage_fully_reported);
        CHECK(finished->stop_reason == llm::StopReason::Unknown);
        CHECK(finished->final_text.empty());
        // The waiter gets the billing fields too, not moved-from husks.
        CHECK(finished->model == "priced-model");
        CHECK(finished->tool_names_invoked == std::vector<std::string>{"read", "read"});
    }
    const std::lock_guard<std::mutex> lock(recorder->mu);
    REQUIRE(recorder->summaries.size() == 1);
    const agent::TurnSummary& summary = recorder->summaries[0];
    CHECK(summary.turn_usage.input_tokens == 3000);
    CHECK(summary.turn_usage.output_tokens == 30);
    CHECK_FALSE(summary.turn_usage_fully_reported);
    CHECK(summary.tool_names_invoked == std::vector<std::string>{"read", "read"});
    CHECK(summary.stop_reason == llm::StopReason::Unknown);

    CHECK(summary.model == "priced-model");
    CHECK(waiter_model == "priced-model");
    // ...and who served it, a failed turn's too.
    CHECK(summary.provider.name == "cloud");
    CHECK(summary.provider.url == "https://api.openai.com/v1");

    // The failure reaches the client exactly once, and the wire terminator
    // still reports it as a failure, not a natural stop.
    bool saw_completed = false;
    std::vector<std::string> errors;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_error()) errors.push_back(event.error().message());
        if (event.has_turn_completed()) {
            saw_completed = true;
            CHECK(event.turn_completed().stop_reason() == v1::STOP_REASON_UNSPECIFIED);
        }
    }
    CHECK(saw_completed);
    REQUIRE(errors.size() == 1);
    switch (failure) {
        case Failure::kLlmError:
            CHECK(errors[0].find("Monthly cost quota exceeded") != std::string::npos);
            break;
        case Failure::kStdException:
            CHECK(errors[0].find("transport blew up") != std::string::npos);
            break;
        case Failure::kNonStandard:
            CHECK(errors[0].find("unrecognized exception") != std::string::npos);
            break;
    }
}

TEST_CASE("tool output reaches the queue as its own event", "[session]") {
    // Tool output is not part of the LLM stream and must not be folded into it:
    // it is lossy by design downstream, while the transcript's ToolResultBlock
    // is the authoritative record.
    SessionFixture fixture;
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>(
        "bash", "streamed output"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash"));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    bool saw_output = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_tool_output_delta()) {
            CHECK(event.tool_output_delta().chunk() == "streamed output");
            CHECK(event.tool_output_delta().tool_use_id() == "call-1");
            saw_output = true;
        }
    }
    CHECK(saw_output);
}

TEST_CASE("every event carries its session id", "[session]") {
    // One client multiplexes several sessions over one channel, so an event
    // without a session id is unroutable.
    SessionFixture fixture;
    fixture.tools_registry.Register(
        std::make_unique<testing::FakeTool>("read", "ok"));
    fixture.Script(testing::ToolUseResponse("call-1", "read"));
    fixture.Script(testing::TextResponse("done", llm::StopReason::EndTurn));
    fixture.Start("sess-42");

    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    const auto events = fixture.DrainQueue();
    REQUIRE_FALSE(events.empty());
    for (const auto& event : events) {
        CHECK(event.session_id() == "sess-42");
    }
}

TEST_CASE("cancelling mid-turn stops the worker without killing the session", "[session]") {
    // Cancel ends the TURN. The session survives and accepts the next one --
    // which is what distinguishes it from Terminate.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("first"));
    fixture.Script(testing::TextResponse("second"));
    fixture.Start();

    fixture.session->Cancel();
    fixture.session->SubmitTurn("hello");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK_FALSE(fixture.session->terminated());

    fixture.session->SubmitTurn("again");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK_FALSE(fixture.session->terminated());
}

TEST_CASE("a cancelled turn does not deny-lock the next one", "[session]") {
    // THE INVARIANT: Session::Cancel ends a turn, Session::Terminate ends a
    // session, and PendingRequests has to distinguish them. It once did not --
    // one permanent latch served both -- so the first CancelTurn made every
    // later permission prompt return "no answer" instantly, which
    // WirePermissionChecker maps to Deny. The session went on reporting itself
    // alive and accepting turns while silently refusing every gated tool, with
    // no log line and nothing on the wire to explain it.
    //
    // Collapse CancelAll() and Shutdown() back into one flag and the second half
    // of this test fails: the prompt never reaches the queue.
    auto fixture = std::make_shared<SessionFixture>();
    fixture->preset.permission_mode = testing::Rules({{"bash", tools::PermissionMode::Ask}});
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* tool_ptr = tool.get();
    fixture->tools_registry.Register(std::move(tool));

    fixture->Script(testing::ToolUseResponse("call-1", "bash"));  // turn 1: cancelled at the gate
    fixture->Script(testing::ToolUseResponse("call-2", "bash"));  // turn 2: answered at the gate
    fixture->Script(testing::TextResponse("done"));
    fixture->Start();

    // Turn 1 parks on the prompt, then the user cancels instead of answering.
    fixture->session->SubmitTurn("run something");
    REQUIRE(WaitForPermissionRequest(*fixture).has_value());
    fixture->session->Cancel();
    REQUIRE(fixture->session->WaitForIdleForTesting(5s));
    REQUIRE_FALSE(fixture->session->terminated());
    CHECK(tool_ptr->calls.empty());  // denied, as a cancelled turn should be

    // Turn 2 must still be able to ask -- and be answered.
    fixture->session->SubmitTurn("run something else");
    const auto request_id = WaitForPermissionRequest(*fixture);
    REQUIRE(request_id.has_value());

    REQUIRE(testing::Transport(*fixture->session)
                .pending()
                .Resolve(*request_id, rpc::PermissionAnswer{tools::PermissionDecision::Allow, {}}));

    REQUIRE(fixture->session->WaitForIdleForTesting(5s));
    CHECK(tool_ptr->calls.size() == 1);
}

TEST_CASE("an advise thread abandoned at the budget polls state that outlives the session",
          "[session][advisor][invariant]") {
    // THE lifetime hazard AdvisorCancelSource's shared state exists for: at
    // budget expiry the advise thread is DETACHED and keeps polling
    // is_cancelled() -- here, potentially past the point where this test
    // terminates and destroys the Session. An earlier draft installed the
    // predicate as `[this] { return IsCancelled(); }` on the Session: the
    // shared_ptr kept the HOLDER alive, not the Session it pointed at, so
    // every post-teardown poll was a use-after-free (the ASan preset fails
    // the run; a plain build reads garbage). The wait below joins the
    // abandoned thread's final poll by observation -- it must have read the
    // generation Terminate moved, from memory nothing else owns any more.
    using namespace std::chrono_literals;

    struct PollsLate : tools::PermissionAdvisor {
        std::optional<tools::PermissionResponse> Advise(
            const tools::PermissionRequest&, const tools::AdvisorContext& ctx) override {
            std::this_thread::sleep_for(500ms);  // the budget (100ms) expires first
            observed.store(ctx.is_cancelled(), std::memory_order_release);
            polls.fetch_add(1, std::memory_order_release);
            return std::nullopt;  // moot: the answer was abandoned at the budget
        }
        std::atomic<bool> observed{false};
        std::atomic<int> polls{0};
    };

    SessionFixture fixture;
    fixture.preset.permission_mode = testing::Rules({{"slow", tools::PermissionMode::Ask}});
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("slow"));
    auto advisor = std::make_shared<PollsLate>();
    // The producer composition (selected_advisor + FinishSessionWiring): the
    // inner checker is the REAL wire checker over a real transport, so the
    // budget's fall-through is the human path and the prompt actually
    // round-trips.
    {
        agent::SessionParams temp;
        temp.session_id = "sess-advise";
        temp.selected_advisor = advisor;
        temp.advisor_timeout = std::chrono::milliseconds{100};
        rpc::FinishSessionWiring(temp);
        fixture.injected_checker = std::move(temp.permission_checker);
        fixture.injected_cancel_source = temp.advisor_cancel_source;
        fixture.injected_transport = temp.transport;
    }
    fixture.Script(testing::ToolUseResponse("tu1", "slow"));
    fixture.Script(testing::TextResponse("unreached"));
    fixture.Start("sess-advise");
    REQUIRE(fixture.session->SubmitTurn("go"));
    const auto request_id = WaitForPermissionRequest(fixture);
    REQUIRE(request_id.has_value());  // the budget expired; the human decides
    REQUIRE(testing::Transport(*fixture.session)
                .pending()
                .Resolve(*request_id, rpc::PermissionAnswer{tools::PermissionDecision::Allow, {}}));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // Terminate moves the generation; destroying the session drops every owner but
    // the detached thread's own copies. The advisor may still be asleep.
    fixture.session->Terminate();
    fixture.session.reset();

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (advisor->polls.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    CHECK(advisor->polls.load() == 1);
    CHECK(advisor->observed.load());
}

TEST_CASE("terminating with a turn in flight joins cleanly", "[session]") {
    // Termination reuses the cancellation path rather than adding a second
    // mechanism. If it hangs, every session teardown leaks its worker.
    auto fixture = std::make_shared<SessionFixture>();
    fixture->tools_registry.Register(
        std::make_unique<testing::FakeTool>("read", "ok"));
    for (int i = 0; i < 20; ++i) {
        fixture->Script(testing::ToolUseResponse("call-" + std::to_string(i), "read"));
    }
    fixture->Script(testing::TextResponse("done"));
    fixture->Start();

    fixture->session->SubmitTurn("go");
    std::this_thread::sleep_for(20ms);

    auto terminated = testing::RunInBackground([fixture] {
        fixture->session->Terminate();
        return true;
    });
    REQUIRE(terminated.WaitFor(5s));
    CHECK(fixture->session->terminated());
}

TEST_CASE("terminating an idle session returns instead of deadlocking on a lost wakeup",
          "[session][invariant]") {
    // THE INVARIANT: Terminate() must wake a worker that is ALREADY PARKED on
    // turn_cv_ with an empty queue -- the ordinary idle state between turns,
    // not a turn in flight (the prior test) or a wedged subscriber queue
    // (the next one). Terminate mutates terminated_ (via exchange, outside
    // mutex_) and then notifies; if the worker evaluates the wait predicate
    // (reading terminated_ == false) in the window between that exchange and
    // the notify, it parks having already missed the wakeup and never wakes.
    // Sleeping past WaitForIdleForTesting before calling Terminate maximizes
    // the chance the worker is genuinely parked in cv.wait when Terminate
    // runs, rather than still unwinding its own turn-boundary bookkeeping.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    fixture.session->SubmitTurn("hello");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    std::this_thread::sleep_for(20ms);

    auto terminated = testing::RunInBackground([&fixture] {
        fixture.session->Terminate();
        return true;
    });
    REQUIRE(terminated.WaitFor(5s));
    CHECK(fixture.session->terminated());
}

TEST_CASE("Session::Terminate survives a throwing event sink without aborting",
          "[session][invariant]") {
    // Terminate() is called from ~Session() (implicitly noexcept), from
    // SessionRegistry::ReaperMain's thread body, and from TerminateAll() --
    // none of which has a handler, so an uncaught throw ANYWHERE inside
    // Terminate() is std::terminate on an ordinary session-lifetime path
    // (a wedged event sink, an allocation failure), not an exotic one.
    // Wraps the real wire event sink so it throws on the terminal
    // SessionEnded event -- the exact call Terminate's own body used to
    // leave unguarded -- and confirms Terminate() still returns and joins
    // cleanly (if it did not, the whole test process would abort here, not
    // just this assertion fail).
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));

    // The real wire transport, except that publishing SessionEnded throws.
    class ThrowOnEnd : public rpc::EventTranslator {
    public:
        using EventTranslator::EventTranslator;
        bool Publish(const agent::SessionEvent& event) override {
            if (std::holds_alternative<agent::SessionEnded>(event)) {
                throw std::runtime_error("event sink exploded on SessionEnded");
            }
            return EventTranslator::Publish(event);
        }
    };
    fixture.injected_transport = std::make_shared<ThrowOnEnd>(
        "sess-throw-terminate", rpc::MakeTransportChannels("sess-throw-terminate"));
    fixture.Start("sess-throw-terminate");

    fixture.session->SubmitTurn("hello");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    auto terminated = testing::RunInBackground([&fixture] {
        fixture.session->Terminate();
        return true;
    });
    REQUIRE(terminated.WaitFor(5s));
    CHECK(fixture.session->terminated());
}

TEST_CASE("terminating a session whose subscriber never drains returns instead of deadlocking",
          "[session][invariant]") {
    // THE INVARIANT (S5): Publish is drop-oldest and never blocks, so NO
    // producer -- worker, reader, watcher -- can be parked on a full queue,
    // and a client that stops draining cannot stall the turn. What can still
    // park is a writer in Pop, and Terminate must unwind it: CloseAll closes
    // every subscriber queue drain-first BEFORE the worker join. The old
    // blocking-Push design once joined first and deadlocked; restore that
    // order and this test wedges rather than fails.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"), {llm::TextDeltaEvent{0, "a chatty response"}});
    fixture.Start();

    // Attach a stream and never drain it -- the missing writer, exactly.
    testing::SessionStream wedged(*fixture.session);
    for (int i = 0; i < 70000; ++i) {
        v1::ServerEvent filler;
        filler.set_session_id("sess-1");
        // Publish always accepts until the broadcaster closes: capacity
        // refusal no longer exists, the queue drops its own oldest instead.
        (void)testing::Transport(*fixture.session).queue().Publish(std::move(filler));
    }
    // The cap is real and reachable, and drop-oldest held it.
    CHECK(wedged.queued() == common::kDefaultEventQueueMaxSize);

    // The turn runs to completion anyway -- the worker is never gated on a
    // client.
    fixture.session->SubmitTurn("hello");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    auto terminated = testing::RunInBackground([&fixture] {
        fixture.session->Terminate();
        return true;
    });
    REQUIRE(terminated.WaitFor(5s));
    CHECK(fixture.session->terminated());
}

// Emits one output chunk -- a publish into whatever queue state the test set
// up -- and then parks on the turn's cancel token until cancelled. The park
// makes the cancel rendezvous deterministic: the loop cannot proceed to its
// next provider call while the tool is parked, so Cancel always lands mid-turn.
class EmittingTool : public tools::Tool {
public:
    EmittingTool(std::string name, std::atomic<bool>& started, std::atomic<bool>& finished)
        : started_(started), finished_(finished) {
        spec_.name = std::move(name);
        spec_.definition.name = spec_.name;
        spec_.definition.description = "emits one output chunk, then parks until cancelled";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        started_.store(true, std::memory_order_release);
        if (ctx.emit_output) ctx.emit_output("chunk");  // must not park, whatever the queue
        emitted_.store(true, std::memory_order_release);
        if (ctx.cancel_token != nullptr) {
            std::unique_lock<std::mutex> lock(ctx.cancel_token->Mu());
            ctx.cancel_token->Cv().wait(lock, [&] { return ctx.cancel_token->IsCancelled(); });
        }
        finished_.store(true, std::memory_order_release);
        return {false, "done"};
    }

    bool emitted() const { return emitted_.load(std::memory_order_acquire); }

private:
    std::atomic<bool>& started_;
    std::atomic<bool>& finished_;
    std::atomic<bool> emitted_{false};
    tools::ToolSpec spec_;
};

TEST_CASE("a turn runs and cancels cleanly while the subscriber queue is full",
          "[session][invariant]") {
    // THE INVARIANT (S5): nothing a CLIENT does -- including never draining --
    // can park a producer. The tool's emit_output publishes into a full queue,
    // which drops its own oldest and keeps going, so the tool finishes on its
    // own and a cancel reaches the turn through the generation/token path
    // alone. The old version of this test asserted the queue unwedge
    // (AbortWaitingProducers) that made that reachable; drop-oldest publish
    // removed the park and the invariant became structural. What must still
    // hold: the turn ends with its TurnCompleted(Cancelled), and the session
    // lives on.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    auto tool = std::make_unique<EmittingTool>("spew", started, finished);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "spew"));
    fixture.Start();

    testing::SessionStream wedged(*fixture.session);
    for (int i = 0; i < 70000; ++i) {
        v1::ServerEvent filler;
        filler.set_session_id("sess-1");
        (void)testing::Transport(*fixture.session).queue().Publish(std::move(filler));
    }

    fixture.session->SubmitTurn("go");
    const auto started_deadline = std::chrono::steady_clock::now() + 5s;
    while (!started.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < started_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(started.load(std::memory_order_acquire));  // the tool ran; its chunk publish dropped
    // Give the chunk publish a moment to have returned: the tool parks only
    // AFTER emit_output comes back, so reaching `emitted` proves the publish
    // into the full queue did not park.
    const auto emitted_deadline = std::chrono::steady_clock::now() + 5s;
    while (!tool_ptr->emitted() && std::chrono::steady_clock::now() < emitted_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK(tool_ptr->emitted());

    fixture.session->Cancel();

    // The parked tool wakes on the cancel token, the turn unwinds, and the
    // TurnCompleted carrying Cancelled is published into the still-full
    // queue -- drop-oldest makes room, so the terminator always lands.
    const auto finished_deadline = std::chrono::steady_clock::now() + 5s;
    while (!finished.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < finished_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK(finished.load(std::memory_order_acquire));

    std::optional<v1::StopReason> observed;
    const auto drained_deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < drained_deadline) {
        for (const auto& event : wedged.Drain()) {
            if (event.has_turn_completed()) observed = event.turn_completed().stop_reason();
        }
        if (observed.has_value()) break;
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(observed.has_value());
    CHECK(*observed == v1::STOP_REASON_CANCELLED);
    CHECK_FALSE(fixture.session->terminated());  // cancel ends the turn, not the session
}

TEST_CASE("a subagent terminated before its turn ran still fires the completion hook",
          "[session][invariant]") {
    // on_turn_finished is the promise a blocking parent waits on. The
    // initial-attach reaper terminates a never-attached child, and a terminate
    // can race SubmitTurn -- in both cases the seeded turn never runs, so
    // RunOneTurn never fires the hook and the ONLY firing left is Terminate's.
    // Without it, the parent's future.get() waits on a promise nothing will
    // ever set, and the blocking parent hangs behind a child that is long gone.
    SessionFixture fixture;
    std::optional<agent::TurnResult> observed;
    fixture.on_turn_finished = [&](const agent::TurnResult& result) { observed = result; };
    fixture.Script(testing::TextResponse("never consumed"));
    fixture.Start();

    // No SubmitTurn: the work queue is empty when the session ends.
    fixture.session->Terminate();

    REQUIRE(observed.has_value());
    CHECK(observed->stop_reason == llm::StopReason::Cancelled);
}

TEST_CASE("the work queue is bounded and refusals are answered on the wire", "[session]") {
    // One turn can run for minutes, so an unbounded work queue let a client
    // enqueue transcript-sized turns faster than the worker consumed them.
    // Beyond the bound the submit must be REFUSED -- and answered, not dropped:
    // a client whose turn silently vanished would simply wait forever.
    auto fixture = std::make_shared<SessionFixture>();
    fixture->preset.permission_mode = testing::Rules({{"bash", tools::PermissionMode::Ask}});
    fixture->tools_registry.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture->Script(testing::ToolUseResponse("call-1", "bash"));  // parks on the prompt
    fixture->Start();

    fixture->session->SubmitTurn("go");
    REQUIRE(WaitForPermissionRequest(*fixture).has_value());  // worker parked; consumes nothing

    int accepted = 0;
    int refused = 0;
    for (int i = 0; i < 1000; ++i) {
        if (fixture->session->SubmitTurn("flood " + std::to_string(i))) {
            ++accepted;
        } else {
            ++refused;
        }
    }
    CHECK(accepted > 0);
    CHECK(refused > 0);
    CHECK(accepted + refused == 1000);

    // Every refusal produced exactly one ErrorEvent -- no silent refusals, and
    // no fabricated answers for the accepted ones.
    int refusal_events = 0;
    for (const auto& event : fixture->DrainQueue()) {
        if (event.has_error() &&
            event.error().message().find("backlog") != std::string::npos) {
            ++refusal_events;
        }
    }
    CHECK(refusal_events == refused);

    fixture->session->Cancel();  // unpark the worker from the prompt
    fixture->session->Terminate();
}

TEST_CASE("cancelling during retry backoff reports Cancelled, not Unknown", "[session]") {
    // CancelTurn landing inside a backoff sleep exits the retry loop without a
    // response, and that path once fell out with StopReason::Unknown. The
    // headless exit code derives from this value -- a user cancel must not
    // report "model error".
    SessionFixture fixture;
    fixture.loop_config.retry_base_delay = 250ms;  // equal-jitter floor is 125ms
    fixture.Start();
    fixture.provider->PushError(
        llm::LlmError(llm::LlmErrorCategory::Transport, "backend is down"));

    fixture.session->SubmitTurn("hello");
    // Deterministic rendezvous: once the failed call is recorded the worker is
    // provably inside SleepForBackoff, so the cancel below cannot land before
    // the turn started (which would make it a legal no-op) -- it must land in
    // the window this test exists to cover.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.provider->call_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(fixture.provider->call_count() == 1);
    fixture.session->Cancel();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    std::optional<v1::StopReason> reported;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_completed()) reported = event.turn_completed().stop_reason();
    }
    REQUIRE(reported.has_value());
    CHECK(*reported == v1::STOP_REASON_CANCELLED);
}

TEST_CASE("a non-standard exception in the turn path degrades instead of terminating",
          "[session][invariant]") {
    // RunOneTurn once caught LlmError and std::exception only -- a throw of any
    // other type escaped WorkerMain and std::terminate the whole server, taking
    // every other session with it. The seq read and the observer notification
    // after the turn are as fallible as the turn itself, so the guard covers
    // them too. This store throws int, which no std::exception catch can see.
    struct ThrowingStore : testing::InMemoryHistoryStore {
        std::int64_t last_appended_seq() const override { throw 42; }
    };

    SessionFixture fixture;
    auto provider = std::make_unique<testing::FakeLlmProvider>();
    provider->PushResponse(testing::TextResponse("hi"));
    auto store = std::make_unique<ThrowingStore>();

    agent::SessionParams params;
    params.session_id = "sess-throw";
    params.agent_preset = "test";
    params.project_root = fixture.project_root;
    rpc::FinishSessionWiring(params);

    agent::Session session(std::move(params), fixture.preset, std::move(provider),
                           std::move(store), fixture.tools_registry, fixture.loop_config,
                           fixture.observers, common::DefaultLogger());

    session.SubmitTurn("hello");
    REQUIRE(session.WaitForIdleForTesting(5s));
    CHECK_FALSE(session.terminated());  // one degraded turn, a live session

    bool saw_error = false;
    for (const auto& event : testing::DrainEvents(session)) {
        if (event.has_error()) saw_error = true;
    }
    CHECK(saw_error);
    session.Terminate();
}

TEST_CASE("RejectCommand answers the request id even when nothing ran", "[session]") {
    // A saturated command pool refuses to run a command whose client is already
    // waiting on a CommandResult. Silence there is a hang for the client, so
    // refusal must still produce an answer.
    SessionFixture fixture;
    fixture.Start();

    agent::QueuedCommand command;
    command.request_id = "cmd-7";
    command.name = "anything";
    fixture.session->RejectCommand(command, "refused for testing");

    const auto events = fixture.DrainQueue();
    REQUIRE(events.size() == 1);
    CHECK(events[0].has_command_result());
    CHECK(events[0].command_result().request_id() == "cmd-7");
    CHECK(events[0].command_result().status() == v1::COMMAND_STATUS_ERROR);
    CHECK(events[0].command_result().message() == "refused for testing");
    fixture.session->Terminate();
}


TEST_CASE("terminate is idempotent", "[session]") {
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    fixture.session->Terminate();
    fixture.session->Terminate();
    CHECK(fixture.session->terminated());
}

TEST_CASE("concurrent Terminate calls do not double-join the worker", "[session][invariant]") {
    // The defect this guards is UB (two threads calling worker_.join() on the
    // same std::thread concurrently), not a wrong return value -- a plain run
    // can pass by luck. This test's job is to give tsan something to look at.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    constexpr int kCallers = 8;
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    threads.reserve(kCallers);
    for (int i = 0; i < kCallers; ++i) {
        threads.emplace_back([&] {
            ready.fetch_add(1);
            while (ready.load() < kCallers) {
            }
            fixture.session->Terminate();
        });
    }
    for (auto& t : threads) t.join();

    CHECK(fixture.session->terminated());
}

TEST_CASE("a second Terminate waits out the first one's whole teardown", "[session][invariant]") {
    // The first caller is held in the task hook -- after SessionEnded and the
    // transport's close -- until the second caller is provably waiting. A
    // second Terminate that returned early used to leave the first still
    // tearing the session down (the destructor case is below).
    SessionFixture fixture;
    std::atomic<bool> hook_entered{false};
    std::atomic<bool> saw_waiter{false};
    std::atomic<bool> hook_done{false};
    fixture.on_turn_finished = [&](const agent::TurnResult&) {
        hook_entered.store(true);
        saw_waiter.store(testing::WaitForDeadline(
            5s, [&] { return fixture.session->TeardownWaitersForTesting() == 1; }));
        hook_done.store(true);
    };
    fixture.Script(testing::TextResponse("never consumed"));
    fixture.Start();

    std::thread first([&] { fixture.session->Terminate(); });
    REQUIRE(testing::WaitForDeadline(5s, [&] { return hook_entered.load(); }));
    fixture.session->Terminate();

    CHECK(saw_waiter.load());
    CHECK(hook_done.load());
    const auto events = fixture.DrainQueue();
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().has_session_ended());
    CHECK(testing::Transport(*fixture.session).queue().closed());
    first.join();
}

TEST_CASE("a destructor that races a Terminate waits out its teardown", "[session][invariant]") {
    // The dangerous second caller: ~Session frees the members the first
    // Terminate is still using unless it waits for that teardown to end.
    SessionFixture fixture;
    std::atomic<agent::Session*> raw{nullptr};
    std::atomic<bool> hook_entered{false};
    std::atomic<bool> saw_waiter{false};
    std::atomic<bool> hook_done{false};
    fixture.on_turn_finished = [&](const agent::TurnResult&) {
        hook_entered.store(true);
        saw_waiter.store(testing::WaitForDeadline(
            5s, [&] { return raw.load()->TeardownWaitersForTesting() == 1; }));
        hook_done.store(true);
    };
    fixture.Script(testing::TextResponse("never consumed"));
    fixture.Start();
    raw.store(fixture.session.get());
    fixture.stream.reset();

    std::thread first([&] { raw.load()->Terminate(); });
    REQUIRE(testing::WaitForDeadline(5s, [&] { return hook_entered.load(); }));
    fixture.session.reset();  // the last owner: ~Session is the second caller

    CHECK(saw_waiter.load());
    CHECK(hook_done.load());
    first.join();
}

TEST_CASE("the queue closes on termination so a writer can finish", "[session]") {
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    fixture.session->SubmitTurn("hello");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    testing::SessionStream stream(*fixture.session);
    fixture.session->Terminate();
    CHECK(testing::Transport(*fixture.session).queue().closed());

    // Drains to exhaustion and then reports closed, rather than blocking.
    while (stream.Pop().has_value()) {
    }
    SUCCEED("writer drained to completion without blocking");
}

TEST_CASE("a turn submitted after termination is ignored", "[session]") {
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    fixture.session->Terminate();
    fixture.session->SubmitTurn("too late");
    CHECK(fixture.store->messages.empty());
}

TEST_CASE(
    "a command submitted to a terminated session is refused, and SessionEnded is the last word",
    "[session][regression]") {
    // Same bug, the command side: SubmitCommand's terminated_ early return
    // used to skip RejectCommand entirely, unlike its own backlog-full
    // sibling three lines below, and a client waiting on this request_id
    // hung. The rejection still runs, but SessionEnded is terminal on the
    // wire: nothing is published after it, the CommandResult included. The
    // client's wait ends on the SessionEnded it already holds (a client
    // retires every command in flight on it).
    //
    // A real transport is built (so EmitEvent has somewhere to land, and this
    // test's DrainQueue can observe it) but its Close is overridden to a
    // no-op: this reproduces the window the real bug lives in
    // (SessionRegistry::Terminate erases the registry entry and flips
    // terminated_ before Session::Terminate gets around to closing the
    // transport) deterministically instead of needing the real race.
    SessionFixture fixture;
    class NeverCloses : public rpc::EventTranslator {
    public:
        using EventTranslator::EventTranslator;
        void Close() override {}
    };
    fixture.injected_transport =
        std::make_shared<NeverCloses>("sess-1", rpc::MakeTransportChannels("sess-1"));
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    fixture.session->Terminate();

    agent::QueuedCommand command;
    command.request_id = "req-1";
    command.name = "cost";
    CHECK_FALSE(fixture.session->SubmitCommand(command));

    const auto events = fixture.DrainQueue();
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().has_session_ended());
}

TEST_CASE("a provider error surfaces as an ErrorEvent and the session survives",
          "[session]") {
    // One failed turn is not a reason to tear down a conversation the user can
    // retry -- but it must be visible, not silent.
    SessionFixture fixture;
    fixture.loop_config.max_retries = 0;
    fixture.Start();
    // No scripted steps: FakeLlmProvider throws a non-retryable RequestError.

    fixture.session->SubmitTurn("hello");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    bool saw_error = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_error()) {
            CHECK_FALSE(event.error().message().empty());
            saw_error = true;
        }
    }
    CHECK(saw_error);
    CHECK_FALSE(fixture.session->terminated());
}

TEST_CASE("observers see the session's whole life", "[session]") {
    struct Recorder : agent::SessionObserver {
        void OnSessionCreated(const agent::SessionInfo& info) override {
            created = info.session_id;
        }
        void OnSessionEnded(const agent::SessionInfo& info) override { ended = info.session_id; }
        void OnTurnCompleted(const agent::SessionInfo&, const agent::TurnSummary& s) override {
            ++turns;
            stop_reason = s.stop_reason;
        }
        std::string created, ended;
        int turns = 0;
        llm::StopReason stop_reason = llm::StopReason::Unknown;
    };

    auto recorder = std::make_shared<Recorder>();
    {
        SessionFixture fixture;
        fixture.observers.Register(recorder);
        fixture.Script(testing::TextResponse("hi"));
        fixture.Start("sess-obs");

        fixture.session->SubmitTurn("hello");
        REQUIRE(fixture.session->WaitForIdleForTesting(5s));
        fixture.session->Terminate();
        fixture.observers.WaitForIdleForTesting();
    }
    CHECK(recorder->created == "sess-obs");
    CHECK(recorder->ended == "sess-obs");
    CHECK(recorder->turns == 1);
    CHECK(recorder->stop_reason == llm::StopReason::EndTurn);
}

TEST_CASE("observers see a FAILED turn end too", "[session][invariant]") {
    // The wire's TurnCompletedEvent fires on every exit path because a client
    // that learns a turn ended only by seeing it succeed hangs on every error.
    // OnTurnCompleted is the same obligation in-process: an observer holding
    // per-turn state has no other end-of-turn signal, so an early return from
    // RunOneTurn's catch blocks leaked it once per failed turn -- and a failing
    // provider is exactly when an observer most wants to know.
    struct Recorder : agent::SessionObserver {
        void OnTurnCompleted(const agent::SessionInfo&, const agent::TurnSummary& s) override {
            ++turns;
            stop_reason = s.stop_reason;
        }
        int turns = 0;
        llm::StopReason stop_reason = llm::StopReason::EndTurn;
    };

    auto recorder = std::make_shared<Recorder>();
    {
        SessionFixture fixture;
        fixture.observers.Register(recorder);
        // Nothing scripted: the fake provider throws, which is what a provider
        // that is down looks like from here.
        fixture.Start("sess-fail");

        fixture.session->SubmitTurn("hello");
        REQUIRE(fixture.session->WaitForIdleForTesting(5s));
        fixture.session->Terminate();
        fixture.observers.WaitForIdleForTesting();
    }
    CHECK(recorder->turns == 1);
    CHECK(recorder->stop_reason == llm::StopReason::Unknown);
}

TEST_CASE("a client-requested run mode overrides the preset's", "[session]") {
    // AllowOnly is a property of the CLIENT, not the config: a headless run has
    // no human to answer a prompt. With the override in force an Ask-gated tool
    // must auto-deny rather than block forever -- so this test completing at all
    // is the assertion.
    SessionFixture fixture;
    fixture.preset.permission_mode = testing::Rules({{"bash", tools::PermissionMode::Ask}});
    fixture.preset.run_mode = tools::PermissionRunMode::Normal;
    fixture.tools_registry.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash"));
    fixture.Script(testing::TextResponse("done"));

    auto provider = std::make_unique<testing::FakeLlmProvider>();
    provider->PushResponse(testing::ToolUseResponse("call-1", "bash"));
    provider->PushResponse(testing::TextResponse("done"));

    agent::SessionParams params;
    params.session_id = "sess-headless";
    params.agent_preset = "test";
    params.project_root = fixture.project_root;
    params.run_mode_override = tools::PermissionRunMode::AllowOnly;
    rpc::FinishSessionWiring(params);

    auto owned_store = std::make_unique<testing::InMemoryHistoryStore>();
    auto* store = owned_store.get();
    agent::Session session(std::move(params), fixture.preset, std::move(provider), std::move(owned_store),
                           fixture.tools_registry, fixture.loop_config, fixture.observers,
                           common::DefaultLogger());
    session.SubmitTurn("run something");
    REQUIRE(session.WaitForIdleForTesting(5s));  // did not block on a prompt
    session.Terminate();

    // The tool was refused, and the refusal is in the transcript as a result
    // block rather than as a missing turn.
    CHECK(store->messages.size() == 4);
}

TEST_CASE("two sessions do not share bash state", "[session]") {
    // The real bash tool, forking real processes, keyed by session id. This is
    // the integration the per-session state map exists for -- and the one that
    // would silently regress into a single global shell.
    testing::TempDir tempdir;
    const auto base = tempdir.path();
    std::filesystem::create_directories(base / "one");
    std::filesystem::create_directories(base / "two");

    tools_bash::BashSessionStateStore store;
    tools_bash::BackgroundTaskRegistry background;

    auto run = [&](const std::string& session_id, const std::filesystem::path& root,
                   const std::string& command) {
        SessionFixture fixture(root);
        fixture.tools_registry.Register(
            tools_bash::MakeBashTool(tools_bash::ParseBashSettings(nlohmann::json::object()), store, background));
        fixture.Script(testing::ToolUseResponse("c1", "bash", {{"command", command}}));
        fixture.Script(testing::TextResponse("done"));
        fixture.Start(session_id);
        fixture.session->SubmitTurn("go");
        REQUIRE(fixture.session->WaitForIdleForTesting(20s));
        fixture.session->Terminate();
    };

    run("sess-a", base / "one", "pwd");
    run("sess-b", base / "two", "pwd");

    CHECK(store.Has("sess-a"));
    CHECK(store.Has("sess-b"));
    CHECK(store.size() == 2);
}

TEST_CASE("ending a session releases only that session's bash state", "[session]") {
    // The leak OnSessionEnded exists to close. Erasing too much would be just as
    // wrong as erasing nothing: a live session would silently lose its cwd.
    tools_bash::BashSessionStateStore store;
    store.Snapshot("sess-a", std::filesystem::temp_directory_path());
    store.Snapshot("sess-b", std::filesystem::temp_directory_path());
    REQUIRE(store.size() == 2);

    struct BashObserver : agent::SessionObserver {
        explicit BashObserver(tools_bash::BashSessionStateStore& s) : store(s) {}
        void OnSessionEnded(const agent::SessionInfo& info) override {
            store.Erase(info.session_id);
        }
        tools_bash::BashSessionStateStore& store;
    };

    agent::SessionObserverRegistry observers(common::DefaultLogger());
    observers.Register(std::make_shared<BashObserver>(store));

    agent::SessionInfo info;
    info.session_id = "sess-a";
    observers.NotifySessionEnded(info);
    observers.WaitForIdleForTesting();

    CHECK_FALSE(store.Has("sess-a"));
    CHECK(store.Has("sess-b"));
    CHECK(store.size() == 1);
}

TEST_CASE("background task events reach observers only while the session lives",
          "[session][session_observer]") {
    // A tool that starts background work and keeps its emit_task_event handle,
    // the way a watcher thread does -- past the call, the turn and the session.
    struct BackgroundTool : testing::FakeTool {
        BackgroundTool() : FakeTool("bg_tool", "started") {}
        tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
            emit = ctx.emit_task_event;
            tools::BackgroundTaskEvent event;
            event.task_id = "t-1";
            event.tool_use_id = "call-1";
            event.command = "sleep 100";
            if (emit) emit(event);
            return FakeTool::execute(input, ctx);
        }
        std::function<void(const tools::BackgroundTaskEvent&)> emit;
    };
    struct TaskRecorder : agent::SessionObserver {
        void OnBackgroundTask(const agent::SessionInfo& info,
                              const tools::BackgroundTaskEvent& event) override {
            std::lock_guard<std::mutex> lock(mu);
            seen.push_back({info.session_id, event});
        }
        void OnSessionEnded(const agent::SessionInfo&) override {
            std::lock_guard<std::mutex> lock(mu);
            ended_after = seen.size();
        }
        std::mutex mu;
        std::vector<std::pair<std::string, tools::BackgroundTaskEvent>> seen;
        std::size_t ended_after = 0;
    };

    SessionFixture fixture;
    auto recorder = std::make_shared<TaskRecorder>();
    fixture.observers.Register(recorder);
    auto tool = std::make_unique<BackgroundTool>();
    auto* bg = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bg_tool"));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start("sess-bg");
    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(bg->emit);

    // Later, from the "watcher": the terminal event.
    tools::BackgroundTaskEvent done;
    done.task_id = "t-1";
    done.state = tools::BackgroundTaskEvent::State::kCompleted;
    bg->emit(done);

    fixture.session->Terminate();
    fixture.session.reset();
    // A watcher reporting after the session ended (its KILLED) is not
    // observed -- and must not reach into the destroyed Session.
    tools::BackgroundTaskEvent killed;
    killed.task_id = "t-1";
    killed.state = tools::BackgroundTaskEvent::State::kKilled;
    bg->emit(killed);
    fixture.observers.WaitForIdleForTesting();

    std::lock_guard<std::mutex> lock(recorder->mu);
    REQUIRE(recorder->seen.size() == 2);
    CHECK(recorder->ended_after == 2);
    CHECK(recorder->seen[0].first == "sess-bg");
    // Stamped by core with the invoking tool's name.
    CHECK(recorder->seen[0].second.tool_name == "bg_tool");
    CHECK(recorder->seen[0].second.state == tools::BackgroundTaskEvent::State::kStarted);
    CHECK(recorder->seen[0].second.command == "sleep 100");
    CHECK(recorder->seen[1].second.state == tools::BackgroundTaskEvent::State::kCompleted);
}

TEST_CASE("a duplicated terminal task event leaves the other live task counted",
          "[session][background]") {
    // The live count gates the reaper and the idle exit: a second terminal
    // event for an ended task must not count down a task still running.
    struct TwoTasksTool : testing::FakeTool {
        TwoTasksTool() : FakeTool("bg_tool", "started") {}
        tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
            emit = ctx.emit_task_event;
            for (const char* id : {"t-1", "t-2"}) {
                tools::BackgroundTaskEvent event;
                event.task_id = id;
                if (emit) emit(event);
            }
            return FakeTool::execute(input, ctx);
        }
        std::function<void(const tools::BackgroundTaskEvent&)> emit;
    };

    SessionFixture fixture;
    auto tool = std::make_unique<TwoTasksTool>();
    auto* bg = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bg_tool"));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start("sess-bg");
    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(bg->emit);
    CHECK(fixture.session->background_tasks_live() == 2);

    tools::BackgroundTaskEvent done;
    done.task_id = "t-1";
    done.state = tools::BackgroundTaskEvent::State::kCompleted;
    bg->emit(done);
    CHECK(fixture.session->background_tasks_live() == 1);
    done.state = tools::BackgroundTaskEvent::State::kKilled;
    bg->emit(done);
    CHECK(fixture.session->background_tasks_live() == 1);

    tools::BackgroundTaskEvent other;
    other.task_id = "t-2";
    other.state = tools::BackgroundTaskEvent::State::kFailed;
    bg->emit(other);
    CHECK(fixture.session->background_tasks_live() == 0);
}

// --- subagent plumbing --------------------------------------------------------
//
// A subagent is the same Session entity, distinguished by its parent and the
// completion hook its starter sets. These tests cover the Session half of
// that wiring; the spawn itself is tested in subagent_test.cpp and
// subagents_plugin_test.cpp.

TEST_CASE("a session fires its turn-finished hook with the final text",
          "[session][subagent]") {
    // The hook is how the spawner captures a subagent's result -- and what a
    // blocking parent is ultimately waiting on.
    SessionFixture fixture;
    agent::TurnResult captured;
    bool fired = false;
    fixture.on_turn_finished = [&](const agent::TurnResult& result) {
        captured = result;
        fired = true;
    };
    fixture.Script(testing::TextResponse("child result"));
    fixture.Start();

    fixture.session->SubmitSeededTurn("do the task", "the-launcher");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    CHECK(fired);
    CHECK(captured.final_text == "child result");
    CHECK(captured.stop_reason == llm::StopReason::EndTurn);
    CHECK_FALSE(captured.hit_max_turns);
}

TEST_CASE("the turn-finished hook fires on a FAILED turn too", "[session][subagent]") {
    // A blocking parent waiting on a child whose provider died must unblock with
    // an error, not hang. Default-constructed TurnResult is the failure value.
    SessionFixture fixture;
    fixture.loop_config.max_retries = 0;
    agent::TurnResult captured;
    bool fired = false;
    fixture.on_turn_finished = [&](const agent::TurnResult& result) {
        captured = result;
        fired = true;
    };
    fixture.Start();
    // Nothing scripted: the fake provider throws a non-retryable RequestError.

    fixture.session->SubmitSeededTurn("do the task", "the-launcher");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    CHECK(fired);
    CHECK(captured.final_text.empty());
    CHECK(captured.stop_reason == llm::StopReason::Unknown);
}

TEST_CASE("a command left queued behind a child's task runs once the task ends",
          "[session][subagent][regression]") {
    // A command queued while a child's task turn runs (a person typing into
    // the child's tab) used to be dropped or refused once that turn ended. It
    // now runs like anywhere else: the fixture wires no command registry, so
    // reaching the dispatcher answers "not available", never "finished".
    SessionFixture fixture;
    fixture.parent_session_id = "parent-1";
    fixture.on_turn_finished = [](const agent::TurnResult&) {};
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitSeededTurn("the task", "the-launcher"));
    agent::QueuedCommand command;
    command.request_id = "cmd-late";
    command.name = "model";
    fixture.session->SubmitCommand(std::move(command));  // behind the turn
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE_FALSE(fixture.session->owned());

    bool answered = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-late") {
            answered = true;
            const std::string& text = event.command_result().message();
            CHECK(text.find("not available") != std::string::npos);
            CHECK(text.find("finished") == std::string::npos);
        }
    }
    CHECK(answered);
}

TEST_CASE("a finished child runs a person's further turns; its parent hears only the task",
          "[session][subagent]") {
    // The completion hook is the task's: it fires once, for the seeded turn.
    // What a person types into the child's tab afterwards runs as in any
    // session, and never reaches the parent.
    SessionFixture fixture;
    int hook_calls = 0;
    fixture.parent_session_id = "parent-1";
    fixture.on_turn_finished = [&](const agent::TurnResult&) { ++hook_calls; };
    fixture.Script(testing::TextResponse("done"));
    fixture.Script(testing::TextResponse("more"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitSeededTurn("the task", "the-launcher"));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE_FALSE(fixture.session->owned());

    REQUIRE(fixture.session->SubmitTurn("one more thing"));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    CHECK(hook_calls == 1);
    CHECK(fixture.provider->call_count() == 2);
    CHECK(fixture.store->Snapshot().size() == 4);
}

TEST_CASE("a queued injected message is appended at a turn boundary", "[session][subagent]") {
    // The non-blocking completion path: a child's worker queues its result while
    // the parent is between turns, and it must land in the transcript whole --
    // never between a tool_use and its tool_result.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("next answer"));
    fixture.Start();

    fixture.session->QueueInjectedMessage(
        llm::Message{llm::Role::User,
                     {llm::ToolResultBlock{"spawn-1", {llm::TextBlock{"child result"}}, false}}});
    fixture.session->SubmitTurn("next turn");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // Order: the injection is flushed at TURN START, so it precedes the seed
    // both in the transcript and in the request the provider saw. (Before the
    // turn-start flush existed, an injection queued while idle landed after
    // the seed and response -- the model never saw it in the turn that should
    // have carried it.)
    const auto& stored = fixture.store->messages;
    REQUIRE(stored.size() == 3);
    REQUIRE(stored[0].role == llm::Role::User);
    REQUIRE(stored[0].content.size() == 1);
    CHECK(std::get<llm::ToolResultBlock>(stored[0].content.front()).tool_use_id == "spawn-1");
    CHECK(stored[1].role == llm::Role::User);       // "next turn"
    CHECK(stored[2].role == llm::Role::Assistant);  // "next answer"
}

TEST_CASE("session cancellation reaches an advisor through the shared cancel source",
          "[session][advisor]") {
    // The producer composes the advised checker before the Session exists, so
    // only the shared AdvisorCancelSource can carry cancellation to the
    // advisor; the Session moves it from Cancel and Terminate. If
    // that wiring breaks, the advisor below never observes the cancel and the
    // turn never completes -- WaitForIdleForTesting fails rather than hanging
    // the suite, and teardown still joins cleanly (terminate also cancels).
    SessionFixture fixture;
    fixture.tools_registry.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.preset.permission_mode = testing::Rules({{"bash", tools::PermissionMode::Ask}});

    auto cancel_source = std::make_shared<tools::AdvisorCancelSource>();
    struct Polling : tools::PermissionAdvisor {
        std::optional<tools::PermissionResponse> Advise(const tools::PermissionRequest&,
                                                        const tools::AdvisorContext& ctx) override {
            while (!ctx.is_cancelled()) std::this_thread::sleep_for(1ms);
            return std::nullopt;  // abstain on cancellation, per the contract
        }
    };
    fixture.injected_checker = std::make_unique<tools::AdvisedPermissionChecker>(
        std::make_shared<Polling>(), std::make_unique<testing::AlwaysDenyPermissionChecker>(),
        cancel_source);
    fixture.injected_cancel_source = cancel_source;

    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "ls"}}));
    fixture.Script(testing::TextResponse("after"));
    fixture.Start();

    fixture.session->SubmitTurn("run it");
    std::this_thread::sleep_for(50ms);  // let the worker reach Advise (or not -- both safe)
    fixture.session->Cancel();

    // The advisor abstained on cancellation; the inner checker denied; the turn
    // ENDED rather than wedging on a blocked advisor.
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
}

TEST_CASE("a cancel landing just before a permission prompt registers never parks the turn",
          "[session][cancel][permission]") {
    // Regression (the cancel-check-to-registration window): Cancel lands after
    // whatever cancel check preceded the prompt (the tool round's, an
    // advisor's) and before the wire checker registers it. The prompt used to
    // register in the post-cancel epoch and wait -- with no unattended
    // timeout, forever -- for an answer to a turn that was over. Made
    // deterministic by a checker that cancels the session itself, on the
    // worker, immediately before the real wire checker runs.
    struct CancelThenAsk : tools::PermissionChecker {
        std::unique_ptr<tools::PermissionChecker> inner;
        std::atomic<agent::Session*> session{nullptr};
        tools::PermissionResponse check(const tools::PermissionRequest& request) override {
            session.load()->Cancel();
            return inner->check(request);
        }
    };
    SessionFixture fixture;
    fixture.preset.permission_mode = testing::Rules({{"slow", tools::PermissionMode::Ask}});
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("slow"));
    auto checker = std::make_unique<CancelThenAsk>();
    auto* checker_ptr = checker.get();
    {
        // The production wire checker over the transport the session will use.
        agent::SessionParams temp;
        temp.session_id = "sess-window";
        rpc::FinishSessionWiring(temp);
        checker->inner = std::move(temp.permission_checker);
        fixture.injected_transport = temp.transport;
    }
    fixture.injected_checker = std::move(checker);
    fixture.Script(testing::ToolUseResponse("tu1", "slow"));
    fixture.Script(testing::TextResponse("unreached"));
    fixture.Start("sess-window");
    checker_ptr->session = fixture.session.get();

    REQUIRE(fixture.session->SubmitTurn("go"));
    REQUIRE(fixture.session->WaitForIdleForTesting(30s));
    for (const auto& event : fixture.DrainQueue()) CHECK_FALSE(event.has_permission_request());
    CHECK(testing::Transport(*fixture.session).pending().pending_count() == 0);
}

TEST_CASE("an advise thread a cancel abandoned stays cancelled after the next turn begins",
          "[session][advisor][cancel]") {
    // Regression: the advisor's cancel was one shared flag the worker cleared
    // at every pop, so an advise thread a cancel abandoned read "not
    // cancelled" once the next turn began and ran on (holding one of the
    // kMaxAbandonedAdvisors slots). Each check now polls its own probe.
    struct Gated : tools::PermissionAdvisor {
        std::optional<tools::PermissionResponse> Advise(const tools::PermissionRequest&,
                                                        const tools::AdvisorContext& ctx) override {
            entered.store(true, std::memory_order_release);
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this] { return released; });
            observed.store(ctx.is_cancelled(), std::memory_order_release);
            polled.store(true, std::memory_order_release);
            return std::nullopt;
        }
        void Release() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                released = true;
            }
            cv.notify_all();
        }
        std::mutex mutex;
        std::condition_variable cv;
        bool released = false;
        std::atomic<bool> entered{false};
        std::atomic<bool> observed{false};
        std::atomic<bool> polled{false};
    };
    auto advisor = std::make_shared<Gated>();
    // The detached advise thread must never be left parked on the gate.
    struct ReleaseOnExit {
        Gated* advisor;
        ~ReleaseOnExit() { advisor->Release(); }
    } release_on_exit{advisor.get()};

    SessionFixture fixture;
    fixture.preset.permission_mode = testing::Rules({{"slow", tools::PermissionMode::Ask}});
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("slow"));
    {
        agent::SessionParams temp;
        temp.session_id = "sess-abandon";
        temp.selected_advisor = advisor;
        // A budget far past the test: only the cancel abandons the wait.
        temp.advisor_timeout = std::chrono::milliseconds{std::chrono::minutes{10}};
        rpc::FinishSessionWiring(temp);
        fixture.injected_checker = std::move(temp.permission_checker);
        fixture.injected_cancel_source = temp.advisor_cancel_source;
        fixture.injected_transport = temp.transport;
    }
    fixture.Script(testing::ToolUseResponse("tu1", "slow"));
    fixture.Script(testing::TextResponse("after the denial"));
    fixture.Script(testing::TextResponse("the next turn"));
    fixture.Start("sess-abandon");

    REQUIRE(fixture.session->SubmitTurn("go"));
    REQUIRE(testing::WaitForDeadline(30s, [&] { return advisor->entered.load(); }));
    fixture.session->Cancel();  // abandons the advise thread, still on the gate
    REQUIRE(fixture.session->WaitForIdleForTesting(30s));

    // The next turn pops (and begins the advisor's next turn) and completes.
    REQUIRE(fixture.session->SubmitTurn("again"));
    REQUIRE(fixture.session->WaitForIdleForTesting(30s));

    advisor->Release();
    REQUIRE(testing::WaitForDeadline(30s, [&] { return advisor->polled.load(); }));
    CHECK(advisor->observed.load());
}

TEST_CASE("an injection on an idle session wakes the worker when the setting is on",
          "[session][background]") {
    // background_wake=true: a background task (or subagent) completing while
    // nobody is waiting must still reach the model -- the worker runs a
    // seedless turn whose user content is the injected messages themselves.
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    fixture.Script(testing::TextResponse("build passed, noted"));
    fixture.Start();

    REQUIRE(fixture.session->QueueInjectedMessage(
        llm::Message{llm::Role::User,
                     {llm::ToolResultBlock{"tu-bg", {llm::TextBlock{"[background task bg-1 "
                                                                "completed] build ok"}},
                                           false}}}));

    // A REAL turn ran: provider called, turn completed, history grew. Wait on
    // the CALL COUNT, not on idle -- an idle session is also the state before
    // the worker has picked the wake turn up, and call_count() is the
    // mutex-guarded accessor: requests() itself may only be read once the
    // worker is provably quiescent (the idle wait below).
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.provider->call_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(fixture.provider->call_count() >= 1);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    const auto& request = fixture.provider->requests().front();
    REQUIRE(request.messages.size() == 1);  // the injection IS the user content
    CHECK(std::get<llm::ToolResultBlock>(request.messages[0].content.front()).tool_use_id ==
          "tu-bg");

    // The transcript records it as the appended message it is.
    const auto& stored = fixture.store->messages;
    REQUIRE(stored.size() == 2);
    CHECK(stored[0].role == llm::Role::User);
    CHECK(stored[1].role == llm::Role::Assistant);

    // And the client saw a turn_completed for the wake turn -- a headless
    // client that had closed its side would otherwise hang.
    bool saw_completed = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_completed()) saw_completed = true;
    }
    CHECK(saw_completed);
}

TEST_CASE("an injection on an idle session does NOT wake the worker by default",
          "[session][background]") {
    // Default off: a wake is a provider call nobody asked for. The message
    // stages; the session stays idle; the next user turn flushes it first.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("later answer"));
    fixture.Start();

    REQUIRE(fixture.session->QueueInjectedMessage(
        llm::Message{llm::Role::User,
                     {llm::ToolResultBlock{"tu-bg", {llm::TextBlock{"[background task bg-1 "
                                                                "completed] build ok"}},
                                           false}}}));

    // No turn ran for it.
    std::this_thread::sleep_for(100ms);
    CHECK(fixture.provider->requests().empty());
    CHECK(fixture.session->WaitForIdleForTesting(100ms));

    // The next turn flushes it BEFORE the seed -- the ordering the loop-level
    // turn-start flush guarantees.
    fixture.Script(testing::TextResponse("with the background result"));
    fixture.session->SubmitTurn("what happened?");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    const auto& request = fixture.provider->requests().front();
    REQUIRE(request.messages.size() == 2);
    CHECK(std::get<llm::ToolResultBlock>(request.messages[0].content.front()).tool_use_id ==
          "tu-bg");
    CHECK(std::get<llm::TextBlock>(request.messages[1].content.front()).text == "what happened?");
}

TEST_CASE("a background result landing during the turn's last reply wakes a turn for it",
          "[session][background]") {
    // The model started background work, then ended its turn to wait. A task
    // that finished while that last reply was streaming missed every flush
    // the model would see: the turn's final flush appended it after the
    // reply, and with the queue now empty only the history says it is owed
    // an answer. It must get one -- a headless run otherwise hears "idle"
    // and exits without the result it stopped to wait for.
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    fixture.Start();
    // Catch2 assertions are not for the worker thread: record, check below.
    std::atomic<bool> queued{false};
    fixture.provider->PushResponseDuring(testing::TextResponse("waiting for the tasks"), [&] {
        queued = fixture.session->QueueInjectedMessage(
            llm::MakeTaskResultMessage("tu-bg", /*is_error=*/true, "boom\n[exit status: 3]"));
    });
    fixture.provider->PushResponse(testing::TextResponse("the task failed with status 3"));

    fixture.session->SubmitTurn("start the tasks, then wait");
    REQUIRE(WaitForCallCount(*fixture.provider, 2));
    CHECK(queued.load());
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    const auto& request = fixture.provider->requests()[1];
    REQUIRE_FALSE(request.messages.empty());
    const auto* text = std::get_if<llm::TextBlock>(&request.messages.back().content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text.starts_with(common::kTaskResultTag));
    const auto stored = fixture.store->Snapshot();
    REQUIRE(stored.size() == 4);  // seed, reply, the result, its answer
    CHECK(stored.back().role == llm::Role::Assistant);
}

TEST_CASE("a background result landing during the last reply waits when the setting is off",
          "[session][background]") {
    // background_wake=false holds a result for the next user turn, wherever
    // it landed.
    SessionFixture fixture;
    fixture.Start();
    std::atomic<bool> queued{false};
    fixture.provider->PushResponseDuring(testing::TextResponse("waiting for the tasks"), [&] {
        queued = fixture.session->QueueInjectedMessage(
            llm::MakeTaskResultMessage("tu-bg", /*is_error=*/false, "ok"));
    });

    fixture.session->SubmitTurn("start the tasks, then wait");
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(queued.load());
    std::this_thread::sleep_for(100ms);
    CHECK(fixture.provider->call_count() == 1);
    CHECK(fixture.session->WaitForIdleForTesting(100ms));
}

namespace {

// A session whose first turn ends naturally and whose task result then lands
// while it is idle: the wake turn that answers it is the provider's 2nd call.
// `wake_steps` script that call and every one after it.
void RunUntilTaskResultWake(SessionFixture& fixture,
                            const std::function<void(testing::FakeLlmProvider&)>& wake_steps) {
    fixture.wake_on_injection = true;
    fixture.loop_config.max_retries = 0;
    fixture.Start();
    fixture.provider->PushResponse(testing::TextResponse("waiting for the tasks"));
    wake_steps(*fixture.provider);
    fixture.session->SubmitTurn("start the tasks, then wait");
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.session->QueueInjectedMessage(
        llm::MakeTaskResultMessage("tu-bg", /*is_error=*/true, "boom\n[exit status: 3]")));
}

llm::LlmError TransientError() {
    return llm::LlmError(llm::LlmErrorCategory::ServerError, "overloaded", 529);
}

}  // namespace

TEST_CASE("a task result a failed turn left unanswered wakes another turn for it",
          "[session][background][failed_turn]") {
    // The reported bug: a lead's tasks finished, their results woke it, and
    // the provider call answering them failed. The results were already in
    // the history, the failed turn was not a natural stop, so nothing woke
    // the session again: it settled, and a `minimal run` exited without them.
    SessionFixture fixture;
    RunUntilTaskResultWake(fixture, [](testing::FakeLlmProvider& provider) {
        provider.PushError(TransientError());
        provider.PushResponse(testing::TextResponse("the task failed with status 3"));
    });

    REQUIRE(WaitForCallCount(*fixture.provider, 3));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    // The retry carried the result the failed turn had flushed.
    const auto& request = fixture.provider->requests()[2];
    const auto* text = std::get_if<llm::TextBlock>(&request.messages.back().content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text.starts_with(common::kTaskResultTag));
    const auto stored = fixture.store->Snapshot();
    REQUIRE(stored.size() == 4);  // seed, reply, the result, its answer
    CHECK(stored.back().role == llm::Role::Assistant);
}

TEST_CASE("failed-turn rewakes stop at the bound on a backend that stays down",
          "[session][background][failed_turn]") {
    SessionFixture fixture;
    RunUntilTaskResultWake(fixture, [](testing::FakeLlmProvider& provider) {
        // More failures than the bound allows turns for: the wake turn, then
        // one per rewake, and one spare nothing may reach.
        for (int i = 0; i < agent::kMaxFailedTurnRewakes + 2; ++i) {
            provider.PushError(TransientError());
        }
    });

    const std::size_t failed_turns = 1 + agent::kMaxFailedTurnRewakes;
    REQUIRE(WaitForCallCount(*fixture.provider, 1 + failed_turns));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    std::this_thread::sleep_for(200ms);
    CHECK(fixture.provider->call_count() == 1 + failed_turns);
    CHECK(fixture.session->settled());
}

TEST_CASE("a turn that failed on a refused request does not wake again",
          "[session][background][failed_turn]") {
    // Not transient: the same history would be refused the same way.
    SessionFixture fixture;
    RunUntilTaskResultWake(fixture, [](testing::FakeLlmProvider& provider) {
        provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError, "bad request", 400));
        provider.PushResponse(testing::TextResponse("never sent"));
    });

    REQUIRE(WaitForCallCount(*fixture.provider, 2));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    std::this_thread::sleep_for(200ms);
    CHECK(fixture.provider->call_count() == 2);
}

TEST_CASE("a failed user turn is not retried by the failed-turn rewake",
          "[session][background][failed_turn]") {
    // The failed turn's own prompt is the unanswered tail: that is the
    // user's to resend, even when a task result landed in front of it.
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    fixture.loop_config.max_retries = 0;
    fixture.Start();
    fixture.provider->PushError(TransientError());
    fixture.provider->PushResponse(testing::TextResponse("never sent"));
    fixture.session->SubmitTurn("hello");
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    std::this_thread::sleep_for(200ms);
    CHECK(fixture.provider->call_count() == 1);
}

TEST_CASE("a task result flushed at a tool boundary of a turn that then failed is answered",
          "[session][background][failed_turn]") {
    // The other way in: the result landed mid-turn, the tool round's boundary
    // flush appended it, and the next provider call failed. background_wake
    // governs the rewake as it governs the wake.
    const bool wake = GENERATE(true, false);
    SessionFixture fixture;
    fixture.wake_on_injection = wake;
    fixture.loop_config.max_retries = 0;
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("read", "ok"));
    fixture.Start();
    std::atomic<bool> queued{false};
    fixture.provider->PushResponseDuring(testing::ToolUseResponse("call-1", "read"), [&] {
        queued = fixture.session->QueueInjectedMessage(
            llm::MakeTaskResultMessage("tu-bg", /*is_error=*/false, "ok"));
    });
    fixture.provider->PushError(TransientError());
    fixture.provider->PushResponse(testing::TextResponse("the task is done"));
    fixture.session->SubmitTurn("read, then wait for the task");
    REQUIRE(WaitForCallCount(*fixture.provider, wake ? 3 : 2));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(queued.load());
    if (wake) {
        CHECK(fixture.store->Snapshot().back().role == llm::Role::Assistant);
    } else {
        std::this_thread::sleep_for(200ms);
        CHECK(fixture.provider->call_count() == 2);
    }
}

TEST_CASE("the injection queue is bounded; over the limit is a refusal, not a queue",
          "[session][background][invariant]") {
    // The work queue (32) and the outbound event queue are documented bounded;
    // this third queue silently was not -- producers are non-blocking subagent
    // completions and background task results (up to 1 MB each) landing on an
    // IDLE parent with wake_on_injection off, which flushes only at the next
    // turn. Over the limit is a refusal the caller logs, the same contract
    // Close has.
    agent::InjectionQueue queue;
    for (std::size_t i = 0; i < agent::kMaxPendingInjections; ++i) {
        REQUIRE(queue.Push(llm::Message{llm::Role::User, {llm::TextBlock{"m"}}}));
    }
    CHECK_FALSE(queue.Push(llm::Message{llm::Role::User, {llm::TextBlock{"overflow"}}}));
    // Drain frees slots.
    std::size_t drained = 0;
    queue.DrainAll([&](llm::Message&&) { ++drained; });
    CHECK(drained == agent::kMaxPendingInjections);
    CHECK(queue.Push(llm::Message{llm::Role::User, {llm::TextBlock{"after drain"}}}));
}

TEST_CASE("a flush that throws keeps the injections it had not reached",
          "[session][background][invariant]") {
    // The sink (a permission check, the steering gate, the store) throwing
    // on one message must not destroy the rest of the batch with it.
    agent::InjectionQueue queue;
    for (const char* text : {"first", "second", "third"}) {
        REQUIRE(queue.Push(llm::Message{llm::Role::User, {llm::TextBlock{text}}}));
    }
    CHECK_THROWS(queue.DrainAll([](llm::Message&& message) {
        if (llm::TextOf(message.content) == "second") throw std::runtime_error("store down");
    }));
    std::vector<std::string> left;
    queue.DrainAll([&](llm::Message&& message) { left.push_back(llm::TextOf(message.content)); });
    CHECK(left == std::vector<std::string>{"third"});
}

TEST_CASE("the injection queue withdraws steered turns by id and leaves out-of-band ones",
          "[session][steering]") {
    agent::InjectionQueue queue;
    REQUIRE(queue.Push(llm::Message{llm::Role::User, {llm::TextBlock{"background result"}}}));
    const auto text = [](const char* words) {
        return llm::Message{llm::Role::User, {llm::TextBlock{words}}};
    };
    REQUIRE(queue.PushSteered(4, agent::kNoSender, text("four")));
    REQUIRE(queue.PushSteered(5, agent::kNoSender, text("five")));
    REQUIRE(queue.PushSteered(6, agent::kNoSender, text("six")));

    CHECK(queue.RemoveSteered(5));
    CHECK_FALSE(queue.RemoveSteered(5));   // gone already
    CHECK_FALSE(queue.RemoveSteered(0));   // 0 never names an out-of-band message
    CHECK(queue.RemoveAllSteered(agent::kNoSender) == std::vector<std::uint64_t>{4, 6});

    std::vector<std::string> left;
    queue.DrainAll([&](llm::Message message) {
        left.push_back(std::get<llm::TextBlock>(message.content.front()).text);
    });
    CHECK(left == std::vector<std::string>{"background result"});
}

TEST_CASE("a steered turn that opens like a notice is still a person's",
          "[session][steering]") {
    // Classified by where it came from, not by its text: a typed prompt
    // starting with a notice tag still wakes the worker and meets the steer
    // gate.
    agent::InjectionQueue queue;
    REQUIRE(queue.Push(llm::MakeTaskResultMessage("tu-1", false, "background")));
    CHECK_FALSE(queue.HasUserText());
    REQUIRE(queue.PushSteered(3, agent::kNoSender,
                              llm::MakeTaskResultMessage("tu-2", false, "typed")));
    CHECK(queue.HasUserText());

    std::vector<bool> steered;
    queue.DrainAll([&](llm::Message, const agent::InjectionGate*, bool is_steered) {
        steered.push_back(is_steered);
    });
    CHECK(steered == std::vector<bool>{false, true});
}

TEST_CASE("a throwing drain sink keeps the messages behind it staged, in order",
          "[session][background]") {
    const auto text = [](const char* words) {
        return llm::Message{llm::Role::User, {llm::TextBlock{words}}};
    };
    agent::InjectionQueue queue;
    REQUIRE(queue.Push(text("one")));
    REQUIRE(queue.Push(text("two")));
    REQUIRE(queue.Push(text("three")));

    std::vector<std::string> seen;
    CHECK_THROWS(queue.DrainAll([&](llm::Message message) {
        seen.push_back(llm::TextOf(message));
        if (seen.size() == 2) throw std::runtime_error("store down");
    }));
    CHECK(seen == std::vector<std::string>{"one", "two"});
    REQUIRE(queue.Push(text("four")));

    std::vector<std::string> left;
    queue.DrainAll([&](llm::Message message) { left.push_back(llm::TextOf(message)); });
    CHECK(left == std::vector<std::string>{"three", "four"});
}

TEST_CASE("the injection queue's flush for a sender leaves another client's steered turns",
          "[session][steering][cancel]") {
    constexpr agent::TurnSender kMine = 1;
    constexpr agent::TurnSender kTheirs = 2;
    const auto text = [](const char* words) {
        return llm::Message{llm::Role::User, {llm::TextBlock{words}}};
    };
    agent::InjectionQueue queue;
    REQUIRE(queue.PushSteered(1, kMine, text("mine")));
    REQUIRE(queue.PushSteered(2, kTheirs, text("theirs")));
    REQUIRE(queue.PushSteered(3, agent::kNoSender, text("nobody's")));

    CHECK(queue.RemoveAllSteered(kMine) == std::vector<std::uint64_t>{1, 3});
    // The other client's turn is still its own to take back.
    CHECK(queue.RemoveAllSteered(kTheirs) == std::vector<std::uint64_t>{2});
}

TEST_CASE("the injection queue gives up its oldest steered turns whole, and no more",
          "[session][steering][cancel]") {
    const auto text = [](const char* words) {
        return llm::Message{llm::Role::User, {llm::TextBlock{words}}};
    };
    agent::InjectionQueue queue;
    REQUIRE(queue.Push(text("background result")));
    REQUIRE(queue.PushSteered(1, 7, text("one")));
    REQUIRE(queue.PushSteered(2, 8, text("two")));

    const auto taken = queue.TakeSteered(1);
    REQUIRE(taken.size() == 1);
    CHECK(taken[0].turn_id == 1);
    CHECK(taken[0].sender == 7);
    CHECK(taken[0].text == "one");
    CHECK(queue.SteeredTurns() == std::vector<std::pair<std::uint64_t, std::string>>{{2, "two"}});
}

TEST_CASE("a task result's id is escaped, so a quote in one cannot claim another's",
          "[session][background]") {
    // The provider's id went into the attribute raw: `x` prefix-matched the
    // opening of `x"`'s result and claimed it.
    agent::InjectionQueue queue;
    const std::string quoted = "x\"";
    REQUIRE(queue.Push(llm::MakeTaskResultMessage(quoted, false, "quoted")));
    CHECK(llm::TaskResultOpening(quoted).find("tool_use_id=\"x&quot;\"") != std::string::npos);
    CHECK(llm::TaskResultOpening("a\nb").find('\n') == std::string::npos);
    CHECK_FALSE(queue.ClaimTaskResult("x").has_value());
    const auto claimed = queue.ClaimTaskResult(quoted);
    REQUIRE(claimed.has_value());
    CHECK(llm::TextOf(*claimed).find("\nquoted\n</task-result>") != std::string::npos);
}

TEST_CASE("the injection queue gives back exactly the claimed task result",
          "[session][background]") {
    agent::InjectionQueue queue;
    REQUIRE(queue.Push(llm::MakeTaskResultMessage("tu-1", false, "one")));
    REQUIRE(queue.Push(llm::Message{llm::Role::User, {llm::TextBlock{"plain"}}}));
    // An id that is a prefix of another must not match it.
    REQUIRE(queue.Push(llm::MakeTaskResultMessage("tu-10", false, "ten")));
    REQUIRE(queue.Push(llm::MakeTaskResultMessage("tu-2", true, "two")));
    // A steered turn and a gated message are never claimed, whatever they say.
    const auto lookalike = llm::MakeTaskResultMessage("tu-3", false, "typed");
    REQUIRE(queue.PushSteered(7, agent::kNoSender, lookalike));
    REQUIRE(queue.Push(llm::MakeTaskResultMessage("tu-4", false, "gated"),
                       agent::InjectionGate{"owner", {}, "summary"}));

    const auto claimed = queue.ClaimTaskResult("tu-1");
    REQUIRE(claimed.has_value());
    CHECK(llm::TextOf(*claimed).find("\none\n") != std::string::npos);
    CHECK_FALSE(queue.ClaimTaskResult("tu-1").has_value());
    CHECK_FALSE(queue.ClaimTaskResult("tu-3").has_value());
    CHECK_FALSE(queue.ClaimTaskResult("tu-4").has_value());
    CHECK_FALSE(queue.ClaimTaskResult("tu-9").has_value());
    CHECK_FALSE(queue.ClaimTaskResult("").has_value());

    std::vector<std::string> left;
    queue.DrainAll([&](llm::Message message) { left.push_back(llm::TextOf(message)); });
    REQUIRE(left.size() == 5);
    CHECK(left[0] == "plain");
    CHECK(left[1].find("\nten\n") != std::string::npos);
    CHECK(left[2].find("\ntwo\n") != std::string::npos);
    CHECK(left[3].find("\ntyped\n") != std::string::npos);
    CHECK(left[4].find("\ngated\n") != std::string::npos);
}

TEST_CASE("SetRunMode applies immediately and announces the mode", "[session][run_mode]") {
    // shift+tab's wire path: the flip is reader-side now (Session::SetRunMode,
    // the same contract as SetPaused), so the executor's mode moves the moment
    // the event lands -- no queued work item, no waiting for a turn boundary.
    // The SessionMetadataEvent it publishes is what every attached client's
    // {permission_mode} segment refreshes from -- without it the press LOOKED
    // like a no-op.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::Bypass));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);
    CHECK(fixture.session->desired_run_mode() == tools::PermissionRunMode::Bypass);

    bool announced = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_session_metadata() &&
            event.session_metadata().permission_mode() == "bypass") {
            announced = true;
        }
    }
    CHECK(announced);
}

TEST_CASE("a mid-turn run-mode switch gates the turn's very next tool call",
          "[session][run_mode][invariant]") {
    // THE BUG THIS FIXES: the switch used to queue a work item, so a shift+tab
    // pressed while the agent sat on a gated tool call applied only at the turn
    // boundary -- the operator's "let it through" did nothing for the turn they
    // pressed it during, and the SAME turn re-prompted for the next call. The
    // flip must be visible to the executor while the worker is parked on the
    // prompt, so the next round's gate sees Bypass and does not ask.
    SessionFixture fixture;
    fixture.preset.permission_mode = testing::Rules({{"bash", tools::PermissionMode::Ask}});
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));

    fixture.Script(testing::ToolUseResponse("call-1", "bash"));  // parks the worker on the Ask
    fixture.Script(testing::ToolUseResponse("call-2", "bash"));  // the SAME turn's next round
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    const auto request_id = WaitForPermissionRequest(fixture);
    REQUIRE(request_id.has_value());  // worker parked on the prompt

    // Reader-side flip, exactly what the SetRunModeEvent handler does.
    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::Bypass));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);

    // An open Ask is NOT retroactively answered by the switch: the operator
    // still answers this one; every later gate sees the new mode.
    REQUIRE(testing::Transport(*fixture.session)
                .pending()
                .Resolve(*request_id, rpc::PermissionAnswer{tools::PermissionDecision::Allow, {}}));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // The second call of the SAME turn ran unasked: two rounds + the closing
    // text against two tool executions, and no second PermissionRequest on the
    // wire. Under the old queued switch this turn would have prompted again.
    CHECK(fixture.provider->call_count() == 3);
    // Post-idle read: the worker joined the wait predicate, so its writes are
    // visible (the same happens-before edge every other post-turn check uses).
    CHECK(tool_ptr->calls.size() == 2);
    int asks = 0;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_permission_request()) ++asks;
    }
    CHECK(asks == 0);
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);
}

TEST_CASE("a borrowed turn does not revert a SetRunMode switch", "[session][run_mode]") {
    // The regression, twice over: PresetRestore first recomputed the executor's
    // run mode from params_/preset_ -- neither of which a shift+tab change
    // writes -- so the next borrowed turn silently reverted the user's switch.
    // It then snapshot-at-pop, which a reader-side flip landing DURING a
    // borrowed turn would race the same way. The restore now reads
    // desired_run_mode_ at restore time: the user's latest word outranks the
    // borrow, whenever it landed.
    testing::TempDir dir;
    std::ofstream(dir.path() / "settings.json")
        << "{\"default_model\": \"main/test-model\"}\n";
    // One provider + one model, so the borrow's model resolution succeeds and
    // the turn reaches the scripted provider (an empty providers.json throws
    // at resolve time and the turn fails before the borrow applies).
    std::ofstream(dir.path() / "providers.json")
        << R"({"providers":{"main":{"backend":"openai",)"
           R"("url":"http://localhost/v1","models":{"test-model":{}}}}})"
        << "\n";
    std::filesystem::create_directories(dir.path() / "agents");
    // Same provider/model as the fixture's preset: a PURE borrow, so the
    // provider-rebind path stays out of it and the test isolates the run-mode
    // restore.
    std::ofstream(dir.path() / "agents" / "test.md")
        << "---\nname: test\nmodel: main/test-model\n---\nborrow body\n";
    agent::AgentPresetRegistry registry(
        dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"));

    SessionFixture fixture(dir.path());
    fixture.preset_registry = &registry;
    // Run the session on the registry's OWN resolved preset: the pop-time
    // transient is registry.Resolve("test") verbatim, so a session preset that
    // matches it keeps the provider-rebind path out of the test and isolates
    // the run-mode restore. The fixture's tool/policy fields are re-applied on
    // top, as the default fixture preset would have carried them.
    fixture.preset = registry.Resolve("test");
    fixture.preset.tools.clear();  // Start offers every registered tool
    fixture.preset.run_mode = tools::PermissionRunMode::Normal;
    fixture.Script(testing::TextResponse("borrowed"));
    fixture.Start();

    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::AllowOnly));
    REQUIRE(fixture.session->run_mode() == tools::PermissionRunMode::AllowOnly);

    agent::QueuedTurn borrowed;
    borrowed.text = "run under the override";
    borrowed.agent_preset = "test";  // the same preset: a pure borrow
    REQUIRE(fixture.session->SubmitTurnWithOverrides(borrowed));
    // Mid-borrow: the provider call is in flight, the borrow's transient state
    // is live on the worker. A flip landing NOW is the race the pop-time
    // snapshot lost.
    REQUIRE(WaitForCallCount(*fixture.provider, 1));

    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::Bypass));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);
    CHECK(fixture.session->desired_run_mode() == tools::PermissionRunMode::Bypass);

    // And a plain turn keeps it too -- the restore must not have leaked the
    // borrow's bookkeeping into the session's sticky state.
    fixture.Script(testing::TextResponse("plain"));
    fixture.session->SubmitTurn("plain");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);
}

TEST_CASE("a per-turn provider override keeps the borrowed provider alive through the turn",
          "[session][regression]") {
    // loop_->SetProvider stores a REFERENCE, so the borrowed instance must be
    // owned for the whole turn. The assertions cannot observe a use-after-free;
    // under ASan this is the reachable repro of one.
    testing::TempDir dir;
    std::ofstream(dir.path() / "settings.json")
        << "{\"default_model\": \"main/test-model\"}\n";
    // Two providers, so the borrow's model resolution picks a DIFFERENT
    // provider entry than the session's own preset -- flipping provider_changed
    // to true and exercising the borrowed-provider construction path.
    std::ofstream(dir.path() / "providers.json")
        << R"({"providers":{)"
           R"("main":{"backend":"fake","url":"http://localhost/v1","models":{"test-model":{}}},)"
           R"("other":{"backend":"fake","url":"http://localhost/v2","models":{"other-model":{}}}}})"
        << "\n";
    std::filesystem::create_directories(dir.path() / "agents");
    std::ofstream(dir.path() / "agents" / "test.md")
        << "---\nname: test\nmodel: main/test-model\n---\nborrow body\n";
    agent::AgentPresetRegistry registry(
        dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"));

    // Every "fake" provider the factory constructs is scripted to answer once;
    // the fixture's own `provider` (the session's sticky one) is never used
    // once the borrow rebinds.
    llm::ProviderFactoryRegistry factories;
    REQUIRE(factories.Register("fake", [](const llm::ProviderConfig&) {
        auto provider = std::make_unique<testing::FakeLlmProvider>();
        provider->PushResponse(testing::TextResponse("borrowed via factory"));
        return provider;
    }));

    agent::ProviderResolver resolver(registry.providers(), factories, common::DefaultLogger());
    SessionFixture fixture(dir.path());
    fixture.preset_registry = &registry;
    fixture.provider_resolver = &resolver;
    fixture.preset = registry.Resolve("test");
    fixture.preset.tools.clear();  // Start offers every registered tool
    fixture.preset.run_mode = tools::PermissionRunMode::Normal;
    fixture.Script(testing::TextResponse("unused"));
    fixture.Start();

    agent::QueuedTurn borrowed;
    borrowed.text = "run on the other provider";
    borrowed.model = "other/other-model";  // a different provider entry -> provider_changed
    REQUIRE(fixture.session->SubmitTurnWithOverrides(borrowed));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // The turn borrowed a provider through the resolver and ran to completion.
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Normal);
}

TEST_CASE("a model-only turn override keeps a Bypass session's run mode",
          "[session][run_mode][regression]") {
    // The borrow clamped every borrowed turn to its preset's run_mode -- the
    // settings default the registry stamps on a resolve, not the session's
    // posture -- so a Bypass session's model-only override ran under Normal
    // and its Ask-gated calls prompted a human.
    testing::TempDir dir;
    std::ofstream(dir.path() / "settings.json")
        << "{\"default_model\": \"main/test-model\"}\n";
    std::ofstream(dir.path() / "providers.json")
        << R"({"providers":{"main":{"backend":"fake",)"
           R"("url":"http://localhost/v1","models":{"test-model":{}}}}})"
        << "\n";
    std::filesystem::create_directories(dir.path() / "agents");
    std::ofstream(dir.path() / "agents" / "test.md")
        << "---\nname: test\nmodel: main/test-model\n---\nborrow body\n";
    agent::AgentPresetRegistry registry(
        dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"));

    // The run mode the provider call saw, read on the worker and checked
    // here. Recorded whichever instance answers: the session's own, or one
    // the resolver builds should the borrow count as another connection.
    std::atomic<agent::Session*> session{nullptr};
    std::atomic<int> seen{-1};
    const auto record = [&] {
        if (const auto* live = session.load()) seen = static_cast<int>(live->run_mode());
    };
    llm::ProviderFactoryRegistry factories;
    REQUIRE(factories.Register("fake", [&](const llm::ProviderConfig&) {
        auto provider = std::make_unique<testing::FakeLlmProvider>();
        provider->PushResponseDuring(testing::TextResponse("borrowed"), record);
        return provider;
    }));
    agent::ProviderResolver resolver(registry.providers(), factories, common::DefaultLogger());
    SessionFixture fixture(dir.path());
    fixture.preset_registry = &registry;
    fixture.provider_resolver = &resolver;
    fixture.preset = registry.Resolve("test");
    fixture.preset.tools.clear();  // Start offers every registered tool
    fixture.preset.run_mode = tools::PermissionRunMode::Normal;
    fixture.Start();
    session = fixture.session.get();
    fixture.provider->PushResponseDuring(testing::TextResponse("borrowed"), record);
    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::Bypass));

    agent::QueuedTurn borrowed;
    borrowed.text = "the same model, named for this turn";
    borrowed.model = "main/test-model";
    REQUIRE(fixture.session->SubmitTurnWithOverrides(borrowed));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    CHECK(seen.load() == static_cast<int>(tools::PermissionRunMode::Bypass));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);
}

TEST_CASE("ApplyPreset rebinds when only the provider entry changes",
          "[session][provider][regression]") {
    // Two providers.json entries can share kind, url and key yet own different
    // cached instances (the cache is keyed by entry name, and each instance
    // carries its entry's resolved config). Switching between them must
    // rebind; comparing only the connection fields kept the old instance.
    llm::ProviderFactoryRegistry factories;
    REQUIRE(factories.Register("fake", [](const llm::ProviderConfig&) {
        return std::make_unique<testing::FakeLlmProvider>();
    }));
    config::ProvidersConfig catalog;
    agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());

    SessionFixture fixture;
    fixture.provider_resolver = &resolver;
    fixture.preset.model_ref = {"main", "m"};
    fixture.preset.provider_kind = "fake";
    fixture.preset.provider.base_url = "http://localhost/v1";
    fixture.Start();
    const auto before = fixture.session->ProviderSnapshot();

    auto switched = fixture.preset;
    switched.model_ref = {"twin", "m"};  // same kind, url and key; different entry
    fixture.session->ApplyPreset(switched);

    const auto after = fixture.session->ProviderSnapshot();
    REQUIRE(after != nullptr);
    CHECK(after != before);
    CHECK(after == resolver.cache().GetOrCreate("twin", "fake", switched.provider));
}

TEST_CASE("SetRunMode is refused on a terminated session and changes nothing",
          "[session][run_mode][invariant]") {
    // The one refusal SetRunMode has (there is no backlog to fill anymore): a
    // terminated session accepts no mode change, and the executor's mode is
    // untouched -- the call cannot half-apply.
    SessionFixture fixture;
    fixture.Start();

    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::AllowOnly));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::AllowOnly);

    fixture.session->Terminate();
    CHECK_FALSE(fixture.session->SetRunMode(tools::PermissionRunMode::Bypass));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::AllowOnly);
}

TEST_CASE("a preset re-resolution does not reset the runtime run mode",
          "[session][run_mode][regression]") {
    // THE REGRESSION: /model (and /agent) land in Session::ApplyPreset, which
    // recomputed desired_run_mode_ from preset_.run_mode -- the global
    // default stamped on every resolve, since no preset can declare a mode --
    // silently resetting a shift+tab'd bypass back to Normal. A preset swap
    // is a model/policy change, not a posture change; the mode the user set
    // (SetRunMode) and the mode the session was created with
    // (params_.run_mode_override) both survive it.
    SessionFixture fixture;
    fixture.Start();

    REQUIRE(fixture.session->SetRunMode(tools::PermissionRunMode::Bypass));
    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);

    auto switched = fixture.preset;
    switched.name = "switched";
    fixture.session->ApplyPreset(switched);

    CHECK(fixture.session->run_mode() == tools::PermissionRunMode::Bypass);
    CHECK(fixture.session->desired_run_mode() == tools::PermissionRunMode::Bypass);
    // The metadata emission still fires (ApplyPreset's contract to every
    // attached client's status bar) -- it must announce the UNCHANGED mode,
    // not a recomputed one.
    bool mode_announced = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_session_metadata() &&
            event.session_metadata().permission_mode() == "bypass") {
            mode_announced = true;
        }
    }
    CHECK(mode_announced);
}

TEST_CASE("a preset switch installs the new preset's permission policy",
          "[session][permissions][regression]") {
    // THE REGRESSION: the executor was built from the creation-time preset
    // and ApplyPreset never touched it, so `/agent plan` from build kept
    // build's `write: ask` -- plan's deny was never enforced.
    SessionFixture fixture;
    fixture.Start();

    auto plan = fixture.preset;
    plan.name = "plan";
    plan.permission_mode = testing::Rules({{"write", tools::PermissionMode::AlwaysDeny}});
    mcp::McpPermissionPolicy plan_mcp;
    plan_mcp.default_mode = tools::PermissionMode::AlwaysDeny;
    plan.permission_models = {mcp::BindMcpPermissionModel(plan_mcp)};
    fixture.session->ApplyPreset(plan);

    REQUIRE(fixture.session->policy().tools.count("write") == 1);
    CHECK(fixture.session->policy().tools.at("write").call.mode ==
          tools::PermissionMode::AlwaysDeny);
    // The plugin models follow the preset too.
    const auto& models = fixture.session->permission_models();
    REQUIRE(models.size() == 1);
    CHECK(static_cast<const mcp::McpPermissionPolicy*>(models.front().layer.get())->default_mode ==
          tools::PermissionMode::AlwaysDeny);
}

TEST_CASE(
    "ApplyPreset rejects the whole switch when the new provider fails to construct",
    "[session][regression]") {
    // The bug: ApplyPreset committed preset_, called loop_->SetPreset, and
    // emitted EmitMetadataChanged() BEFORE attempting the provider rebuild.
    // On rebuild failure, the client had already been told a model switch
    // happened -- and the next turn would send the NEW preset's model name
    // to the OLD provider connection. Fixed: the rebuild now runs first, and
    // a failure leaves preset_/the announced metadata untouched.
    SessionFixture fixture;  // no provider_resolver set: any provider switch fails
    fixture.Start();

    const std::string original_name = fixture.session->info().agent_preset;
    const std::string original_kind = fixture.session->preset_snapshot().provider_kind;

    auto switched = fixture.preset;
    switched.name = "switched-but-should-fail";
    switched.provider_kind = "some-other-backend";  // differs -> provider_changed
    CHECK_FALSE(fixture.session->ApplyPreset(switched).empty());  // refused, with why

    // Nothing committed: same preset kind, same session-info name.
    CHECK(fixture.session->preset_snapshot().provider_kind == original_kind);
    CHECK(fixture.session->info().agent_preset == original_name);

    // No metadata event announcing the new (never-applied) preset name.
    bool announced_new_name = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_session_metadata() &&
            event.session_metadata().agent_preset() == "switched-but-should-fail") {
            announced_new_name = true;
        }
    }
    CHECK_FALSE(announced_new_name);
}

TEST_CASE("a session-creation run-mode override survives a preset re-resolution",
          "[session][run_mode]") {
    // The other legitimate writer: params_.run_mode_override (the client's
    // --run-mode, or a child's inherited run mode) fixed the mode at construction.
    // ApplyPreset removing its recompute must not free a preset to win over
    // it either -- the mode simply never moves. Built directly (not through
    // the fixture) because the creation override rides SessionParams, the
    // same shape the headless-override test above uses.
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("unused"));

    agent::SessionParams params;
    params.session_id = "sess-creation-override";
    params.agent_preset = "test";
    params.project_root = fixture.project_root;
    params.run_mode_override = tools::PermissionRunMode::Bypass;
    rpc::FinishSessionWiring(params);

    auto owned_store = std::make_unique<testing::InMemoryHistoryStore>();
    agent::Session session(std::move(params), fixture.preset,
                           std::make_unique<testing::FakeLlmProvider>(),
                           std::move(owned_store), fixture.tools_registry, fixture.loop_config,
                           fixture.observers, common::DefaultLogger());

    CHECK(session.run_mode() == tools::PermissionRunMode::Bypass);
    session.ApplyPreset(fixture.preset);
    CHECK(session.run_mode() == tools::PermissionRunMode::Bypass);
    CHECK(session.desired_run_mode() == tools::PermissionRunMode::Bypass);
    session.Terminate();
}

TEST_CASE("ApplyPreset refreshes info_ and announces the new metadata", "[session][metadata]") {
    // /agent and /model land here: without the info_ refresh the tab label and
    // {agent} kept the session's ORIGINAL preset, and without the event every
    // attached client's status bar stayed stale until re-attach.
    SessionFixture fixture;
    fixture.Start();

    auto switched = fixture.preset;
    switched.key = "switched";
    switched.name = "Switched (display)";  // never what the session records
    switched.context_window_tokens = 123456;
    fixture.session->ApplyPreset(switched);

    bool announced = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_session_metadata() &&
            event.session_metadata().agent_preset() == "switched" &&
            event.session_metadata().context_window_tokens() == 123456) {
            announced = true;
        }
    }
    CHECK(announced);
    CHECK(fixture.session->info().agent_preset == "switched");
}

// --- pause (SetPausedEvent) and real-time steering ----------------------------
//
// The fence semantics: pause fences NEW work only. The tool round in flight
// when the pause lands runs to completion and persists its REAL results; the
// turn ends STOP_REASON_PAUSED at the tool-call-return boundary and no further
// provider call happens. Resume (explicit or via a user message) continues
// from the paired transcript.

namespace {

bool WaitForToolStarted(std::atomic<bool>& started, std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!started.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    return started.load(std::memory_order_acquire);
}

}  // namespace

TEST_CASE("pause ends the turn at the tool-call return with real results persisted",
          "[session][pause]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("must not be consumed"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));  // the worker is parked inside the tool
    fixture.session->SetPaused(true);
    CHECK(fixture.session->paused());
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // The in-flight round completed and persisted; the loop never reached the
    // second provider call.
    CHECK(fixture.provider->call_count() == 1);
    const auto& stored = fixture.store->messages;
    REQUIRE(stored.size() == 3);  // user, assistant(tool_use), user(tool_result)
    CHECK(stored.back().role == llm::Role::User);
    REQUIRE(std::holds_alternative<llm::ToolResultBlock>(stored.back().content.front()));
    CHECK_FALSE(fixture.session->terminated());

    // The wire: the turn reports PAUSED and the metadata carries the state.
    // One pass over one drain: the metadata event precedes TurnCompleted on
    // the wire (SetPaused emits it before the turn ends), so a second drain
    // here would only see what the first already consumed.
    std::optional<v1::StopReason> stop;
    bool saw_paused_metadata = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_completed()) stop = event.turn_completed().stop_reason();
        if (event.has_session_metadata() && event.session_metadata().paused()) {
            saw_paused_metadata = true;
        }
    }
    REQUIRE(stop.has_value());
    CHECK(*stop == v1::STOP_REASON_PAUSED);
    CHECK(saw_paused_metadata);
}

TEST_CASE("an explicit resume runs the seedless continuation from the persisted results",
          "[session][pause]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("continued after resume"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.provider->call_count() == 1);

    // Unpause with nothing queued: the resume kick is the seedless wake turn.
    fixture.session->SetPaused(false);
    CHECK_FALSE(fixture.session->paused());
    // The worker is parked when the notify lands, so WaitForIdle would return
    // before it even wakes -- poll the provider instead.
    REQUIRE(WaitForCallCount(*fixture.provider, 2));

    CHECK(fixture.provider->call_count() == 2);
    // The call count proves the continuation STARTED, not that its appends
    // finished -- the assistant reply lands after the provider returns. Quiesce
    // the worker, then read the store through its mutexed snapshot (the raw
    // `messages` vector is exactly the race the fake's header warns about).
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    const auto stored = fixture.store->Snapshot();
    REQUIRE(stored.size() == 4);
    CHECK(stored.back().role == llm::Role::Assistant);
    // The continuation's request carried the persisted tool results -- the
    // model sees what the paused turn did.
    const auto& request = fixture.provider->requests()[1];
    REQUIRE(request.messages.size() == 3);
    CHECK(std::holds_alternative<llm::ToolResultBlock>(request.messages.back().content.front()));
}

TEST_CASE("a user submission auto-resumes a paused session", "[session][pause]") {
    SessionFixture fixture;  // pause_auto_resume_on_submit defaults to on
    fixture.Script(testing::TextResponse("hello there"));
    fixture.Start();

    fixture.session->SetPaused(true);
    CHECK(fixture.session->paused());
    fixture.session->SubmitTurn("anyone there?");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    CHECK_FALSE(fixture.session->paused());
    CHECK(fixture.provider->call_count() == 1);
    const auto& stored = fixture.store->messages;
    REQUIRE(stored.size() == 2);
    CHECK(stored.back().role == llm::Role::Assistant);
}

TEST_CASE("a paused session holds turns and wakes but still runs commands",
          "[session][pause]") {
    // The "pause to reconfigure" affordance: /model, /agent and rewinds are
    // non-turn work the worker keeps running; turns and wake-turns wait.
    SessionFixture fixture;
    fixture.pause_auto_resume_on_submit = false;  // provable hold
    fixture.wake_on_injection = true;             // ...and the wake holds too
    fixture.Script(testing::TextResponse("held until resume"));
    fixture.Start();

    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->SubmitTurn("held"));
    std::this_thread::sleep_for(50ms);
    CHECK(fixture.provider->call_count() == 0);  // held, not run

    // A command still executes while the turn is held (commands_ is null in
    // this fixture, so the answer is the "not available" error -- but that is
    // the command RUNNING, on the worker, beside the held turn).
    agent::QueuedCommand command;
    command.request_id = "cmd-pause";
    command.name = "anything";
    REQUIRE(fixture.session->SubmitCommand(command));
    bool answered = false;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!answered && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_command_result() &&
                event.command_result().request_id() == "cmd-pause") {
                answered = true;
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(answered);
    CHECK(fixture.provider->call_count() == 0);  // the held turn is still held

    // Unpause releases the held turn.
    fixture.session->SetPaused(false);
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    // The call count proves the turn STARTED, not that its appends finished --
    // quiesce the worker, then read the store through its mutexed snapshot.
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.store->Snapshot().size() == 2);
}

TEST_CASE("two fenced commands both run before the turns their pause holds",
          "[session][pause]") {
    // The second fenced command arrives with the pause already raised by the
    // first: it shares that pause, so the first one's lift does not let the
    // held turn run between the two.
    SessionFixture fixture;
    fixture.pause_auto_resume_on_submit = false;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("held turn"));
    fixture.Script(testing::TextResponse("continuation"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitTurn("go"));
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurn("held"));
    for (const char* id : {"fence-1", "fence-2"}) {
        agent::QueuedCommand command;
        command.request_id = id;
        command.name = "anything";
        REQUIRE(fixture.session->SubmitFenced(std::move(command), /*compaction=*/false));
    }
    CHECK(fixture.session->paused());
    tool_ptr->Release();

    // Both commands answered, then the held turn's start: the second
    // TurnStarted (the first is "go") comes after the second command.
    std::vector<std::string> order;
    int turns_started = 0;
    REQUIRE(testing::WaitForDeadline(5s, [&] {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_command_result()) order.push_back(event.command_result().request_id());
            if (event.has_turn_started() && ++turns_started == 2) order.emplace_back("turn");
        }
        return order.size() == 3;
    }));
    CHECK(order == std::vector<std::string>{"fence-1", "fence-2", "turn"});
    CHECK_FALSE(fixture.session->paused());
}

TEST_CASE("cancel beats pause", "[session][pause]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("must not be consumed"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);
    // The cancel fires the tool's token, which wakes the gated tool; the turn
    // unwinds as CANCELLED and the pause state is gone with it.
    fixture.session->Cancel();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    CHECK_FALSE(fixture.session->paused());
    CHECK(fixture.provider->call_count() == 1);
    // One drain, both assertions: the metadata (paused=false, from Cancel)
    // precedes TurnCompleted on the wire.
    std::optional<v1::StopReason> stop;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_completed()) stop = event.turn_completed().stop_reason();
    }
    REQUIRE(stop.has_value());
    CHECK(*stop == v1::STOP_REASON_CANCELLED);
}

TEST_CASE("a paused session holds the injection wake until resume", "[session][pause]") {
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    fixture.Script(testing::TextResponse("wake answer"));
    fixture.Start();

    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->QueueInjectedMessage(
        llm::Message{llm::Role::User,
                     {llm::ToolResultBlock{"bg-1", {llm::TextBlock{"task finished"}}, false}}}));
    std::this_thread::sleep_for(50ms);
    CHECK(fixture.provider->call_count() == 0);  // no provider call nobody asked for

    fixture.session->SetPaused(false);
    REQUIRE(WaitForCallCount(*fixture.provider, 1));  // the seedless wake ran on resume
}

TEST_CASE("a turn that ends paused stores its outcome and its pause in one write",
          "[session][pause]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);   // the reader: flips the gate, writes nothing
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    const auto outcomes = fixture.store->Outcomes();
    REQUIRE(outcomes.size() == 1);
    CHECK(outcomes[0].stop_reason == "paused");
    CHECK(outcomes[0].pause_state == session::PauseState::kPausedWithContinuation);
    // Nothing else: the outcome's write already holds what the gate holds.
    CHECK(fixture.store->PauseWrites().empty());
}

TEST_CASE("an idle pause and resume are stored by the worker, with no provider call",
          "[session][pause]") {
    SessionFixture fixture;
    fixture.Start();

    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));   // waits for the write
    CHECK(fixture.store->PauseWrites() ==
          std::vector<session::PauseState>{session::PauseState::kPaused});
    fixture.session->SetPaused(false);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.store->PauseWrites() ==
          std::vector<session::PauseState>{session::PauseState::kPaused,
                                           session::PauseState::kNotPaused});
    // The worker wrote them, never the reader (this thread).
    for (const auto& writer : fixture.store->PauseWriters()) {
        CHECK(writer != std::this_thread::get_id());
    }
    CHECK(fixture.provider->call_count() == 0);
    CHECK(fixture.store->Outcomes().empty());
}

TEST_CASE("storing the pause runs no turn the pause holds", "[session][pause]") {
    // The turn and a background result are queued while the worker is
    // inside the pause's write: the write's wake must not turn into their
    // pop or their wake.
    SessionFixture fixture;
    fixture.pause_auto_resume_on_submit = false;   // the turn is held
    fixture.wake_on_injection = true;              // and so is the wake
    fixture.Script(testing::TextResponse("held until resume"));
    std::promise<void> in_write;
    std::promise<void> release;
    auto released = release.get_future().share();
    bool first = true;
    fixture.Start();
    fixture.store->during_pause_write = [&in_write, released, first]() mutable {
        if (!std::exchange(first, false)) return;
        in_write.set_value();
        released.wait();
    };

    fixture.session->SetPaused(true);
    REQUIRE(in_write.get_future().wait_for(5s) == std::future_status::ready);
    REQUIRE(fixture.session->SubmitTurn("held"));
    REQUIRE(fixture.session->QueueInjectedMessage(
        llm::Message{llm::Role::User,
                     {llm::ToolResultBlock{"bg-1", {llm::TextBlock{"task finished"}}, false}}}));
    release.set_value();

    // A command behind the write runs; the turn is still held, and nothing
    // called the model.
    agent::QueuedCommand command;
    command.request_id = "after-write";
    command.name = "anything";
    REQUIRE(fixture.session->SubmitCommand(command));
    bool answered = false;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!answered && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_command_result() &&
                event.command_result().request_id() == "after-write") {
                answered = true;
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(answered);
    CHECK(fixture.store->PauseWrites().front() == session::PauseState::kPaused);
    CHECK(fixture.provider->call_count() == 0);
    CHECK(fixture.session->QueuedWorkForTesting() == 1);
}

TEST_CASE("a close stores the pause a turn left unstored", "[session][pause]") {
    // The turn's outcome write fails, so the store never took the pause the
    // person set mid-tool; the worker, ending, writes nothing more. What the
    // row keeps is Terminate's own write.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Start();
    fixture.store->fail_row_writes = true;

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);
    fixture.session->Terminate();   // cancels the tool; the round ends cancelled
    CHECK(fixture.store->Outcomes().empty());
    CHECK(fixture.store->PauseWrites() ==
          std::vector<session::PauseState>{session::PauseState::kPaused});
    CHECK(fixture.store->StoredPause() == session::PauseState::kPaused);
}

TEST_CASE("a pause the store refuses is not retried until it changes", "[session][pause]") {
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("still works"));
    fixture.Start();
    fixture.store->fail_pause_writes = true;

    fixture.session->SetPaused(true);
    // Returns: the failed write counts as tried (logged), so the worker does
    // not spin on a broken store.
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.store->PauseWrites().size() == 1);
    CHECK(fixture.store->StoredPause() == session::PauseState::kNotPaused);   // refused
    CHECK(fixture.session->paused());
    // The session goes on: a message auto-resumes it and runs its turn.
    REQUIRE(fixture.session->SubmitTurn("hello"));
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK_FALSE(fixture.session->paused());
}

TEST_CASE("a close tries a refused pause write once more", "[session][pause]") {
    SessionFixture fixture;
    fixture.Start();
    fixture.store->fail_pause_writes = true;
    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.store->PauseWrites().size() == 1);
    REQUIRE(fixture.store->StoredPause() == session::PauseState::kNotPaused);
    // The live session is the pause's only copy: it does not let the server
    // exit, or the reaper take it.
    CHECK_FALSE(fixture.session->settled());

    fixture.store->fail_pause_writes = false;   // the worker is parked
    fixture.session->Terminate();
    CHECK(fixture.store->PauseWrites().size() == 2);
    CHECK(fixture.store->StoredPause() == session::PauseState::kPaused);
}

TEST_CASE("a session started from a stored pause is paused, and owes what was stored",
          "[session][pause]") {
    SessionFixture fixture;
    fixture.after_wiring = [](agent::SessionParams& params) {
        params.stored_pause_state = session::PauseState::kContinuationPending;
    };
    fixture.Script(testing::TextResponse("continued"));
    fixture.Start();

    CHECK(fixture.session->paused());
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.provider->call_count() == 0);
    // Owed, not paused, comes back paused and owed -- and is stored so.
    CHECK(fixture.store->PauseWrites() ==
          std::vector<session::PauseState>{session::PauseState::kPausedWithContinuation});

    fixture.session->SetPaused(false);
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.store->StoredPause() == session::PauseState::kNotPaused);
}

namespace {

// Whether any text block, or any tool result's text, in `messages` holds
// `needle`.
template <typename Messages>
bool MessagesMention(const Messages& messages, const std::string& needle) {
    for (const auto& message : messages) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (text->text.find(needle) != std::string::npos) return true;
            } else if (const auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
                for (const auto& part : result->content) {
                    const auto* inner = std::get_if<llm::TextBlock>(&part);
                    if (inner != nullptr && inner->text.find(needle) != std::string::npos) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool RequestMentions(const llm::ChatRequest& request, const std::string& needle) {
    return MessagesMention(request.messages, needle);
}

bool StoreMentions(const testing::InMemoryHistoryStore& store, const std::string& needle) {
    const auto stored = store.Snapshot();
    return MessagesMention(stored, needle);
}

llm::Message TaskResult(const std::string& text) {
    return llm::Message{llm::Role::User,
                        {llm::ToolResultBlock{"bg-1", {llm::TextBlock{text}}, false}}};
}

}  // namespace

TEST_CASE("what arrives while paused is written down, and answered at the resume",
          "[session][pause]") {
    SessionFixture fixture;
    fixture.wake_on_injection = true;
    fixture.Script(testing::TextResponse("answered it"));
    fixture.Start();
    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(fixture.session->QueueInjectedMessage(TaskResult("task finished")));
    // The flush-only item: in the store, owed, no provider call -- and
    // nothing left in memory, so the session may let the server exit.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!StoreMentions(*fixture.store, "task finished") &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(StoreMentions(*fixture.store, "task finished"));
    CHECK(fixture.store->StoredPause() == session::PauseState::kPausedWithContinuation);
    CHECK(fixture.provider->call_count() == 0);
    CHECK(fixture.session->paused());
    CHECK(fixture.session->settled());

    fixture.session->SetPaused(false);
    REQUIRE(WaitForCallCount(*fixture.provider, 1));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(RequestMentions(fixture.provider->requests().front(), "task finished"));
}

TEST_CASE("a result background_wake leaves for the next turn is written down, and owes nothing",
          "[session][pause]") {
    SessionFixture fixture;   // wake_on_injection off
    fixture.Script(testing::TextResponse("a person's signal, answered"));
    fixture.Start();
    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(fixture.session->QueueInjectedMessage(TaskResult("quiet result")));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!StoreMentions(*fixture.store, "quiet result") &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(StoreMentions(*fixture.store, "quiet result"));
    CHECK(fixture.store->StoredPause() == session::PauseState::kPaused);   // nothing owed
    CHECK(fixture.session->settled());

    SECTION("the resume runs nothing for it") {
        fixture.session->SetPaused(false);
        REQUIRE(fixture.session->WaitForIdleForTesting(5s));
        CHECK(fixture.provider->call_count() == 0);
    }
    SECTION("user text -- a delivered signal -- is owed whatever the setting") {
        REQUIRE(fixture.session->QueueInjectedMessage(
            llm::Message{llm::Role::User,
                         {llm::TextBlock{"<signal source=\"test\">look</signal>"}}}));
        const auto later = std::chrono::steady_clock::now() + 5s;
        while (fixture.store->StoredPause() != session::PauseState::kPausedWithContinuation &&
               std::chrono::steady_clock::now() < later) {
            std::this_thread::sleep_for(1ms);
        }
        CHECK(fixture.store->StoredPause() == session::PauseState::kPausedWithContinuation);
        CHECK(fixture.provider->call_count() == 0);
        fixture.session->SetPaused(false);
        REQUIRE(WaitForCallCount(*fixture.provider, 1));
        REQUIRE(fixture.session->WaitForIdleForTesting(5s));
        CHECK(RequestMentions(fixture.provider->requests().front(), "look"));
    }
}

TEST_CASE("a cancel before the pause does not stop what arrives later from being owed",
          "[session][pause]") {
    // The flush compares against the cancel generation it started under,
    // not the last turn's: an earlier /cancel must not make every later
    // arrival look cancelled.
    SessionFixture fixture;
    fixture.Start();
    fixture.session->SetPaused(true);
    fixture.session->Cancel();   // clears the pause
    REQUIRE_FALSE(fixture.session->paused());
    fixture.session->SetPaused(true);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE(fixture.session->QueueInjectedMessage(llm::Message{
        llm::Role::User, {llm::TextBlock{"<signal source=\"test\">after</signal>"}}}));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.store->StoredPause() != session::PauseState::kPausedWithContinuation &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK(fixture.store->StoredPause() == session::PauseState::kPausedWithContinuation);
    CHECK(fixture.provider->call_count() == 0);
}

TEST_CASE("a queued turn announces when it starts running, by its queued id",
          "[session][turn_started]") {
    SessionFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitTurn("hello"));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    std::uint64_t queued_id = 0;
    std::uint64_t started_id = 0;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_queued()) queued_id = event.turn_queued().turn_id();
        if (event.has_turn_started()) started_id = event.turn_started().turn_id();
    }
    CHECK(queued_id != 0);
    CHECK(started_id == queued_id);
}

TEST_CASE("a mid-turn submission steers into the running turn's next request",
          "[session][steering]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("after tools"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));  // mid-turn, provably
    REQUIRE(fixture.session->SubmitTurn("steer me"));
    // The steering answer: accepted with steered=true, not a queue row.
    bool saw_steered = false;
    const auto queued_deadline = std::chrono::steady_clock::now() + 5s;
    while (!saw_steered && std::chrono::steady_clock::now() < queued_deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_turn_queued() && event.turn_queued().steered()) saw_steered = true;
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(saw_steered);

    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    // The steering text reached the model IN the round after the tool
    // results: [..., assistant(tool_use), user(tool_results), user(steering)]
    // in one request.
    CHECK(fixture.provider->call_count() == 2);
    const auto& request = fixture.provider->requests()[1];
    REQUIRE(request.messages.size() == 4);
    CHECK(request.messages.back().role == llm::Role::User);
    const auto* text = std::get_if<llm::TextBlock>(&request.messages.back().content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text == "steer me");
    // ...and it persisted at the boundary, keeping the transcript paired.
    const auto& stored = fixture.store->messages;
    REQUIRE(stored.size() == 5);
    const auto* stored_text =
        std::get_if<llm::TextBlock>(&stored[3].content.front());
    REQUIRE(stored_text != nullptr);
    CHECK(stored_text->text == "steer me");
}

TEST_CASE("a steered message is cancellable until its boundary flush", "[session][steering]") {
    // Sending mid-turn used to be irrevocable: the steered message sat on the
    // injection queue with no id there, so CancelQueuedTurn answered
    // removed=false and the client offered no cancel at all.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("after tools"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurn("never mind"));
    std::uint64_t steered_id = 0;
    const auto queued_deadline = std::chrono::steady_clock::now() + 5s;
    while (steered_id == 0 && std::chrono::steady_clock::now() < queued_deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_turn_queued() && event.turn_queued().steered()) {
                steered_id = event.turn_queued().turn_id();
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(steered_id != 0);

    fixture.session->CancelQueuedTurn(steered_id);
    bool removed = false;
    const auto canceled_deadline = std::chrono::steady_clock::now() + 5s;
    bool answered = false;
    while (!answered && std::chrono::steady_clock::now() < canceled_deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_turn_canceled() && event.turn_canceled().turn_id() == steered_id) {
                answered = true;
                removed = event.turn_canceled().removed();
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(answered);
    CHECK(removed);

    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    // The withdrawn text never reached the model or the transcript.
    REQUIRE(fixture.provider->call_count() == 2);
    for (const auto& message : fixture.provider->requests()[1].messages) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                CHECK(text->text != "never mind");
            }
        }
    }
    CHECK(fixture.store->messages.size() == 4);   // go, tool_use, tool_result, reply

    // Once flushed, it stands: a second cancel of the same id is removed=false.
    fixture.session->CancelQueuedTurn(steered_id);
    bool late_answered = false;
    const auto late_deadline = std::chrono::steady_clock::now() + 5s;
    while (!late_answered && std::chrono::steady_clock::now() < late_deadline) {
        for (const auto& event : fixture.DrainQueue()) {
            if (event.has_turn_canceled() && event.turn_canceled().turn_id() == steered_id) {
                late_answered = true;
                CHECK_FALSE(event.turn_canceled().removed());
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(late_answered);
}

namespace {

// What the fixture's stream carried, read in order: Await pops until an event
// matches, keeping what follows for the next Await. The deadline only bounds
// a test that would otherwise hang; the order is the stream's.
struct EventLog {
    explicit EventLog(SessionFixture& f) : fixture(f) {}

    SessionFixture& fixture;
    std::vector<v1::ServerEvent> events;
    std::size_t read = 0;

    template <typename Match>
    std::optional<v1::ServerEvent> Await(Match match) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (true) {
            while (read < events.size()) {
                const auto& event = events[read++];
                if (match(event)) return event;
            }
            if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
            auto more = fixture.DrainQueue();
            if (more.empty()) std::this_thread::sleep_for(1ms);
            for (auto& event : more) events.push_back(std::move(event));
        }
    }
    std::optional<std::uint64_t> AwaitQueued(const std::string& request_id) {
        const auto queued = Await([&](const v1::ServerEvent& e) {
            return e.has_turn_queued() && e.turn_queued().request_id() == request_id;
        });
        if (!queued) return std::nullopt;
        return queued->turn_queued().turn_id();
    }
    std::optional<v1::StopReason> AwaitCompleted() {
        const auto done = Await([](const v1::ServerEvent& e) { return e.has_turn_completed(); });
        if (!done) return std::nullopt;
        return done->turn_completed().stop_reason();
    }
};

agent::QueuedTurn OwnTurn(std::string text, std::string request_id) {
    agent::QueuedTurn turn;
    turn.text = std::move(text);
    turn.request_id = std::move(request_id);
    turn.own_turn = true;   // queued behind a running turn, never steered in
    return turn;
}

agent::QueuedTurn OwnTurn(std::string text, std::string request_id, agent::TurnSender sender) {
    auto turn = OwnTurn(std::move(text), std::move(request_id));
    turn.sender = sender;
    return turn;
}

}  // namespace

TEST_CASE("a cancel naming a turn that ended never reaches the turn after it",
          "[session][cancel]") {
    // Two clients share the session: the first one's cancel crosses its turn's
    // end, and the second one's turn is running when it lands. Pinned with
    // gates, not timing: the cancel arrives exactly in that losing order.
    SessionFixture fixture;
    std::atomic<bool> first_started{false};
    std::atomic<bool> second_started{false};
    auto first_gate = std::make_unique<testing::GatedTool>("gate_first", first_started);
    auto second_gate = std::make_unique<testing::GatedTool>("gate_second", second_started);
    auto* first_ptr = first_gate.get();
    auto* second_ptr = second_gate.get();
    fixture.tools_registry.Register(std::move(first_gate));
    fixture.tools_registry.Register(std::move(second_gate));
    fixture.Script(testing::ToolUseResponse("call-1", "gate_first"));
    fixture.Script(testing::TextResponse("first done"));
    fixture.Script(testing::ToolUseResponse("call-2", "gate_second"));
    fixture.Script(testing::TextResponse("second done"));
    fixture.Start();
    EventLog log{fixture};

    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("first", "a")));
    const auto first_id = log.AwaitQueued("a");
    REQUIRE(first_id.has_value());
    REQUIRE(WaitForToolStarted(first_started));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("second", "b")));
    const auto second_id = log.AwaitQueued("b");
    REQUIRE(second_id.has_value());

    // The first turn ends; the second runs, parked in its tool.
    first_ptr->Release();
    REQUIRE(log.AwaitCompleted() == v1::STOP_REASON_END_TURN);
    REQUIRE(WaitForToolStarted(second_started));

    // The first client's cancel lands now: for its turn, which is over.
    fixture.session->CancelTurn(*first_id, /*include_queued=*/true, agent::kNoSender);

    second_ptr->Release();
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_END_TURN);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.provider->call_count() == 4);
    // Nothing of the second turn was withdrawn or cancelled either.
    for (std::size_t i = 0; i < log.events.size(); ++i) {
        CHECK_FALSE(log.events[i].has_turn_canceled());
    }
}

TEST_CASE("a cancel naming a queued turn withdraws it; naming the running one cancels it",
          "[session][cancel]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    fixture.tools_registry.Register(std::make_unique<testing::GatedTool>("gate", started));
    // The running turn makes one call (the cancel ends it after its tool);
    // the reply is the queued turn's that stays.
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("the other turn's reply"));
    fixture.Start();
    EventLog log{fixture};

    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("running", "a")));
    const auto running_id = log.AwaitQueued("a");
    REQUIRE(running_id.has_value());
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("queued", "b")));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("also queued", "c")));
    const auto queued_id = log.AwaitQueued("b");
    const auto other_id = log.AwaitQueued("c");
    REQUIRE(queued_id.has_value());
    REQUIRE(other_id.has_value());

    // Still queued: withdrawn, and only it -- include_queued is the running
    // turn's flush, and this cancel is not for the running turn.
    fixture.session->CancelTurn(*queued_id, /*include_queued=*/true, agent::kNoSender);
    const auto withdrawn = log.Await([](const v1::ServerEvent& e) { return e.has_turn_canceled(); });
    REQUIRE(withdrawn.has_value());
    CHECK(withdrawn->turn_canceled().turn_id() == *queued_id);
    CHECK(withdrawn->turn_canceled().removed());

    // Running: cancelled, without the flush the other queued turn runs.
    fixture.session->CancelTurn(*running_id, /*include_queued=*/false, agent::kNoSender);
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_CANCELLED);
    const auto next = log.Await([](const v1::ServerEvent& e) { return e.has_turn_started(); });
    REQUIRE(next.has_value());
    CHECK(next->turn_started().turn_id() == *other_id);
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_END_TURN);
}

TEST_CASE("a cancel naming the running turn with include_queued withdraws the queue first",
          "[session][cancel]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    fixture.tools_registry.Register(std::make_unique<testing::GatedTool>("gate", started));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Start();
    EventLog log{fixture};

    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("running", "a")));
    const auto running_id = log.AwaitQueued("a");
    REQUIRE(running_id.has_value());
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("queued", "b")));
    const auto queued_id = log.AwaitQueued("b");
    REQUIRE(queued_id.has_value());

    fixture.session->CancelTurn(*running_id, /*include_queued=*/true, agent::kNoSender);
    const auto withdrawn = log.Await([](const v1::ServerEvent& e) { return e.has_turn_canceled(); });
    REQUIRE(withdrawn.has_value());
    CHECK(withdrawn->turn_canceled().turn_id() == *queued_id);
    CHECK(withdrawn->turn_canceled().removed());
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_CANCELLED);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    // The queued turn never ran: one provider call, the cancelled turn's.
    CHECK(fixture.provider->call_count() == 1);
}

TEST_CASE("a cancel's include_queued withdraws the canceller's queued turns, not another client's",
          "[session][cancel]") {
    // Two clients queue behind the first one's running turn. Its cancel with
    // include_queued takes back its own queued turn and the one no client
    // sent; the other client's stays queued, and runs.
    constexpr agent::TurnSender kMine = 1;
    constexpr agent::TurnSender kTheirs = 2;
    SessionFixture fixture;
    std::atomic<bool> started{false};
    fixture.tools_registry.Register(std::make_unique<testing::GatedTool>("gate", started));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("their reply"));
    fixture.Start();
    EventLog log{fixture};

    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("running", "a", kMine)));
    const auto running_id = log.AwaitQueued("a");
    REQUIRE(running_id.has_value());
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("my queued", "b", kMine)));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("their queued", "c", kTheirs)));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("nobody's", "d", agent::kNoSender)));
    const auto mine_id = log.AwaitQueued("b");
    const auto theirs_id = log.AwaitQueued("c");
    const auto nobodys_id = log.AwaitQueued("d");
    REQUIRE(mine_id.has_value());
    REQUIRE(theirs_id.has_value());
    REQUIRE(nobodys_id.has_value());

    fixture.session->CancelTurn(*running_id, /*include_queued=*/true, kMine);
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_CANCELLED);
    const auto next = log.Await([](const v1::ServerEvent& e) { return e.has_turn_started(); });
    REQUIRE(next.has_value());
    CHECK(next->turn_started().turn_id() == *theirs_id);
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_END_TURN);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.provider->call_count() == 2);

    std::vector<std::uint64_t> withdrawn;
    for (const auto& event : log.events) {
        if (event.has_turn_canceled() && event.turn_canceled().removed()) {
            withdrawn.push_back(event.turn_canceled().turn_id());
        }
    }
    CHECK(withdrawn == std::vector<std::uint64_t>{*mine_id, *nobodys_id});
}

TEST_CASE("an untargeted queue flush takes the sender's turns; one with no sender takes all",
          "[session][cancel]") {
    // CancelAllQueuedTurns is the flush a cancel with no turn id makes (an
    // old client's). A sender's flush leaves the other client's turn; one no
    // client asked for takes every turn, as every flush did before turns
    // had a sender.
    constexpr agent::TurnSender kMine = 1;
    constexpr agent::TurnSender kTheirs = 2;
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("running done"));
    fixture.Start();
    EventLog log{fixture};

    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("running", "a", kMine)));
    REQUIRE(log.AwaitQueued("a").has_value());
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("mine", "b", kMine)));
    REQUIRE(fixture.session->SubmitTurnWithOverrides(OwnTurn("theirs", "c", kTheirs)));
    const auto mine_id = log.AwaitQueued("b");
    const auto theirs_id = log.AwaitQueued("c");
    REQUIRE(mine_id.has_value());
    REQUIRE(theirs_id.has_value());

    fixture.session->CancelAllQueuedTurns(kMine);
    const auto first = log.Await([](const v1::ServerEvent& e) { return e.has_turn_canceled(); });
    REQUIRE(first.has_value());
    CHECK(first->turn_canceled().turn_id() == *mine_id);
    REQUIRE(fixture.session->QueuedTurns().size() == 1);
    CHECK(fixture.session->QueuedTurns().front().turn_id == *theirs_id);

    fixture.session->CancelAllQueuedTurns(agent::kNoSender);
    const auto second = log.Await([&](const v1::ServerEvent& e) {
        return e.has_turn_canceled() && e.turn_canceled().turn_id() != *mine_id;
    });
    REQUIRE(second.has_value());
    CHECK(second->turn_canceled().turn_id() == *theirs_id);
    CHECK(fixture.session->QueuedTurns().empty());

    tool_ptr->Release();
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_END_TURN);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.provider->call_count() == 2);
}

TEST_CASE("a cancel naming a turn whose end went out leaves the pause it ended on",
          "[session][cancel][pause]") {
    // The turn ended PAUSED and its TurnCompletedEvent is out; a cancel for
    // it arriving now (here: from the turn's own end hook, on the worker,
    // which is exactly that window) must not clear the pause -- that would
    // run the continuation the operator paused.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("a continuation nobody asked for"));
    std::atomic<std::uint64_t> turn_id{0};
    fixture.on_turn_finished = [&](const agent::TurnResult&) {
        fixture.session->CancelTurn(turn_id.load(), /*include_queued=*/false, agent::kNoSender);
    };
    fixture.Start();
    EventLog log{fixture};

    REQUIRE(fixture.session->SubmitSeededTurn("go", "the-launcher"));
    const auto queued = log.Await([](const v1::ServerEvent& e) { return e.has_turn_queued(); });
    REQUIRE(queued.has_value());
    turn_id.store(queued->turn_queued().turn_id());
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);
    tool_ptr->Release();
    CHECK(log.AwaitCompleted() == v1::STOP_REASON_PAUSED);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.session->paused());
    CHECK(fixture.provider->call_count() == 1);
}

TEST_CASE("a steering message that missed the flush is answered by a seedless continuation",
          "[session][steering]") {
    // The model had already returned EndTurn by the time the user typed; the
    // final flush appends the message but nothing answers it. The worker's
    // wait predicate treats a pending user-text injection as explicit intent
    // and runs a seedless continuation -- regardless of wake_on_injection.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("done before you typed"));
    fixture.Script(testing::TextResponse("answering the steering"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.provider->call_count() == 2);

    // Arrives after the turn ended: the flush already ran, so this rides the
    // sweep. (Session::QueueInjectedMessage is exactly what the routing in
    // SubmitTurnWithOverrides would have produced.)
    REQUIRE(fixture.session->QueueInjectedMessage(testing::UserText("late steering")));
    REQUIRE(WaitForCallCount(*fixture.provider, 3));

    CHECK(fixture.provider->call_count() == 3);
    // The call count proves the continuation STARTED, not that its appends
    // finished -- quiesce the worker, then read the store through its mutexed
    // snapshot (the raw `messages` vector is the race the fake's header warns
    // about).
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    const auto& request = fixture.provider->requests()[2];
    REQUIRE_FALSE(request.messages.empty());
    const auto* text = std::get_if<llm::TextBlock>(&request.messages.back().content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text == "late steering");
    const auto stored = fixture.store->Snapshot();
    REQUIRE(stored.size() == 6);
    CHECK(stored.back().role == llm::Role::Assistant);
}

// --- seeded turns -------------------------------------------------------------------

TEST_CASE("in a child session, a typed turn meets the turn gates and a seeded one skips them",
          "[session][seeded]") {
    // A turn another session's model wrote (a child's task) is not a user
    // prompt: the prompt vetoes are for what a person typed, and refusing the
    // seed would strand the session that started this one. They key on who
    // wrote the text, not on the session having a parent: a person typing
    // into a child's tab meets them as anywhere.
    class RejectAll final : public agent::TurnGate {
    public:
        std::optional<std::string> Check(const agent::TurnGateRequest&) override {
            return "typed prompts are refused here";
        }
    };
    agent::TurnGateRegistry gates(common::DefaultLogger());
    gates.Register(std::make_shared<RejectAll>());
    SessionFixture fixture;
    fixture.loop_config.turn_gates = &gates;
    fixture.parent_session_id = "parent-1";
    fixture.Script(testing::TextResponse("ran"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitTurn("typed"));
    REQUIRE(fixture.session->WaitForIdleForTesting(10s));
    CHECK(fixture.provider->call_count() == 0);
    bool rejected = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_error() && event.error().message().find("typed prompts are refused here") !=
                                     std::string::npos) {
            rejected = true;
        }
    }
    CHECK(rejected);

    REQUIRE(fixture.session->SubmitSeededTurn("written by a model", "the-launcher"));
    REQUIRE(fixture.session->WaitForIdleForTesting(10s));
    CHECK(fixture.provider->call_count() == 1);
}

TEST_CASE("a steered message meets the turn gates as a continuation", "[session][steering]") {
    // Steering used to skip the plugin gates: pressing enter while the model
    // worked put text into the turn that a gate guarding the preset's input
    // would have refused as a turn of its own. The gate sees it as a
    // continuation under the running turn's preset; a refusal drops that
    // message only, says why, and the turn goes on.
    class Recording final : public agent::TurnGate {
    public:
        std::optional<std::string> Check(const agent::TurnGateRequest& request) override {
            std::lock_guard<std::mutex> lock(mutex);
            seen.push_back({request.prompt, request.continues_session, request.preset.key});
            if (request.prompt == "steered text") return "not this one";
            return std::nullopt;
        }
        struct Seen {
            std::string prompt;
            bool continues_session = false;
            std::string preset;
        };
        std::mutex mutex;
        std::vector<Seen> seen;
    };
    auto gate = std::make_shared<Recording>();
    agent::TurnGateRegistry gates(common::DefaultLogger());
    gates.Register(gate);
    SessionFixture fixture;
    fixture.loop_config.turn_gates = &gates;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("after tools"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitTurn("go"));
    REQUIRE(WaitForToolStarted(started));
    REQUIRE(fixture.session->SubmitTurn("steered text"));  // mid-turn: rides the flush
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(10s));

    bool told = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_error() &&
            event.error().message() == "steered message rejected: not this one") {
            told = true;
        }
    }
    CHECK(told);
    REQUIRE(fixture.provider->call_count() == 2);
    for (const auto& message : fixture.provider->requests()[1].messages) {
        CHECK(llm::TextOf(message) != "steered text");
    }
    CHECK(fixture.store->messages.size() == 4);  // go, tool_use, tool_result, reply
    CHECK(fixture.store->messages.back().role == llm::Role::Assistant);

    std::lock_guard<std::mutex> lock(gate->mutex);
    REQUIRE(gate->seen.size() == 2);
    CHECK(gate->seen[0].prompt == "go");
    CHECK_FALSE(gate->seen[0].continues_session);   // the session's first turn
    CHECK(gate->seen[1].prompt == "steered text");
    CHECK(gate->seen[1].continues_session);
    CHECK(gate->seen[1].preset == gate->seen[0].preset);
}

TEST_CASE("in a child session, a seeded turn's @ is text and a typed turn's is a mention",
          "[session][seeded]") {
    // @-mention expansion is for a person's typed turns, a child's tab
    // included: a model's prose with an '@' (an address, a handle) must reach
    // the model verbatim.
    SessionFixture fixture;
    fixture.parent_session_id = "parent-1";
    std::ofstream(fixture.project_root / "notes.txt") << "secret notes\n";
    fixture.Script(testing::TextResponse("one"));
    fixture.Script(testing::TextResponse("two"));
    fixture.Start();

    REQUIRE(fixture.session->SubmitSeededTurn("read @notes.txt", "the-launcher"));
    REQUIRE(fixture.session->WaitForIdleForTesting(10s));
    REQUIRE(fixture.session->SubmitTurn("read @notes.txt"));
    REQUIRE(fixture.session->WaitForIdleForTesting(10s));

    const auto& requests = fixture.provider->requests();
    REQUIRE(requests.size() == 2);
    const auto mentions = [](const llm::ChatRequest& request) {
        for (const auto& message : request.messages) {
            if (llm::TextOf(message).find("secret notes") != std::string::npos) return true;
        }
        return false;
    };
    CHECK_FALSE(mentions(requests[0]));
    CHECK(mentions(requests[1]));
}

TEST_CASE("a seeded turn submitted mid-turn is its own turn, never steered",
          "[session][seeded][steering]") {
    // A seeded turn is another session's task, not a word into the running
    // turn: it queues behind it and runs as a turn of its own.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("after tools"));
    fixture.Script(testing::TextResponse("seeded done"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));  // mid-turn, provably
    REQUIRE(fixture.session->SubmitSeededTurn("a task of its own", "the-launcher"));
    bool steered = false;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_queued() && event.turn_queued().steered()) steered = true;
    }
    CHECK_FALSE(steered);

    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(10s));
    REQUIRE(fixture.provider->call_count() == 3);
    // The running turn's next request never carried it...
    for (const auto& message : fixture.provider->requests()[1].messages) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                CHECK(text->text != "a task of its own");
            }
        }
    }
    // ...its own turn did, as its last message.
    const auto& own = fixture.provider->requests()[2].messages.back();
    REQUIRE_FALSE(own.content.empty());
    const auto* text = std::get_if<llm::TextBlock>(&own.content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text == "a task of its own");
}

TEST_CASE("the session's running tasks are the STARTED ones with no terminal event yet",
          "[session][background]") {
    // ToolContext::running_tasks reads these: the node plugin refuses a
    // result while one runs.
    agent::SessionChannels channels;
    using State = tools::BackgroundTaskEvent::State;
    const auto event = [](std::string tool, std::string id, State state, std::string command) {
        tools::BackgroundTaskEvent e;
        e.tool_name = std::move(tool);
        e.task_id = std::move(id);
        e.state = state;
        e.tool_use_id = "call-" + e.task_id;
        e.command = std::move(command);
        return e;
    };
    channels.TrackTask(event("bash", "bg-1", State::kStarted, "make"));
    channels.TrackTask(event("python_exec", "py-1", State::kStarted, "train()"));
    // Ids are per producer: the same id under another tool is another task.
    channels.TrackTask(event("other", "bg-1", State::kStarted, "x"));
    CHECK(channels.RunningTasks().size() == 3);

    channels.TrackTask(event("bash", "bg-1", State::kCompleted, ""));
    channels.TrackTask(event("other", "bg-1", State::kKilled, ""));
    const auto running = channels.RunningTasks();
    REQUIRE(running.size() == 1);
    CHECK(running.front().task_id == "py-1");
    CHECK(running.front().tool_name == "python_exec");
    CHECK(running.front().command == "train()");
    // The call that started it: what its <task-result> is keyed by.
    CHECK(running.front().tool_use_id == "call-py-1");
    // A duplicated terminal event changes nothing.
    channels.TrackTask(event("bash", "bg-1", State::kFailed, ""));
    CHECK(channels.RunningTasks().size() == 1);
}

TEST_CASE("an overflow resync snapshots what is owed, queued and open, and replays the prompt",
          "[session][stream_attachment][resync]") {
    // m27 and M12: the overflow that dropped events may have dropped the
    // PermissionRequest the worker is parked on, a TurnQueued/TurnCanceled
    // pair, a CommandResult. The notice the writer delivers carries the
    // session's state to replace the client's with, and the open prompt is
    // replayed behind it -- otherwise nothing ever shows it again.
    SessionFixture fixture;
    fixture.preset.permission_mode = testing::Rules({{"slow", tools::PermissionMode::Ask}});
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("slow"));
    fixture.Script(testing::ToolUseResponse("tu1", "slow"));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();
    auto& transport = testing::Transport(*fixture.session);

    REQUIRE(fixture.session->SubmitTurn("go"));
    const auto request_id = WaitForPermissionRequest(fixture);
    REQUIRE(request_id.has_value());   // the worker is parked on it

    // Mid-turn: a steered message, a turn with an override (which queues), and
    // a switch the reader accepted, all waiting behind the parked turn.
    REQUIRE(fixture.session->SubmitTurn("steer this"));
    agent::QueuedTurn queued;
    queued.text = "run later";
    queued.agent_preset = "other";
    REQUIRE(fixture.session->SubmitTurnWithOverrides(queued));
    transport.in_flight().Accepted("sel-1");
    agent::QueuedSelection selection;
    selection.request_id = "sel-1";
    selection.target = agent::QueuedSelection::Target::kModel;
    REQUIRE(fixture.session->SubmitSelection(selection));
    // A request answered before the notice is not owed any more.
    transport.in_flight().Accepted("cmd-done");
    agent::QueuedCommand answered;
    answered.request_id = "cmd-done";
    answered.name = "x";
    fixture.session->RejectCommand(answered, "no");

    std::vector<v1::TurnQueuedEvent> acks;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_turn_queued()) acks.push_back(event.turn_queued());
    }
    REQUIRE(acks.size() == 2);

    rpc::StreamAttachment attachment(*fixture.session);
    // Overflow this stream's queue: everything queued for it so far (the
    // late-attach notice, the attach-time replay) is evicted.
    v1::ServerEvent filler;
    filler.set_session_id(fixture.session->info().session_id);
    filler.mutable_notice()->set_message("filler");
    bool published = true;
    for (std::size_t i = 0; i <= common::kDefaultEventQueueMaxSize; ++i) {
        published = attachment.PublishTo(filler) && published;
    }
    REQUIRE(published);

    std::optional<v1::ServerEvent> resync;
    int replays = 0;
    // Pop (not TryPop): the writer's drain, where the notice is completed.
    while (transport.queue().queued(attachment.handle()) > 0) {
        auto event = attachment.Pop();
        if (!event) break;
        if (event->has_resync_required() && event->resync_required().reason() == "overflow") {
            resync = std::move(event);
        } else if (resync && event->has_permission_request()) {
            CHECK(event->permission_request().request_id() == *request_id);
            ++replays;
        }
    }
    REQUIRE(resync.has_value());
    CHECK(replays == 1);   // replayed once, behind the notice
    const auto& notice = resync->resync_required();
    CHECK(notice.turn_in_flight());
    REQUIRE(notice.has_snapshot());
    const auto& snapshot = notice.snapshot();
    REQUIRE(snapshot.commands_in_flight_size() == 1);
    CHECK(snapshot.commands_in_flight(0) == "sel-1");
    REQUIRE(snapshot.open_prompts_size() == 1);
    CHECK(snapshot.open_prompts(0) == *request_id);
    // Steered first (they flush at the running turn's boundary), then the queue.
    REQUIRE(snapshot.queued_turns_size() == 2);
    for (int i = 0; i < 2; ++i) {
        const auto& turn = snapshot.queued_turns(i);
        const auto ack = std::find_if(acks.begin(), acks.end(), [&turn](const auto& a) {
            return a.turn_id() == turn.turn_id();
        });
        REQUIRE(ack != acks.end());
        CHECK(turn.text() == ack->text());
        CHECK(turn.steered() == ack->steered());
    }
    CHECK(snapshot.queued_turns(0).text() == "steer this");
    CHECK(snapshot.queued_turns(0).steered());
    CHECK(snapshot.queued_turns(1).text() == "run later");
    CHECK_FALSE(snapshot.queued_turns(1).steered());

    // The replayed prompt is the live one: answering it runs the turn on.
    REQUIRE(transport.pending().Resolve(
        *request_id, rpc::PermissionAnswer{tools::PermissionDecision::Allow, {}}));
}

TEST_CASE("a core switch is answered under its request_id, a refusal included",
          "[session][core_switch]") {
    // The fixture wires no preset registry: the switch runs on the worker
    // and answers why it cannot apply, and the answer settles what is owed.
    SessionFixture fixture;
    fixture.Start();
    auto& transport = testing::Transport(*fixture.session);
    transport.in_flight().Accepted("sw-1");
    agent::QueuedSelection selection;
    selection.request_id = "sw-1";
    selection.target = agent::QueuedSelection::Target::kAgentPreset;
    selection.value = "other";
    REQUIRE(fixture.session->SubmitSelection(selection));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    std::optional<v1::CommandResult> answer;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_command_result()) answer = event.command_result();
    }
    REQUIRE(answer.has_value());
    CHECK(answer->request_id() == "sw-1");
    CHECK(answer->status() == v1::COMMAND_STATUS_ERROR);
    CHECK(transport.in_flight().Snapshot().empty());

    // A malformed model ref is answered by name.
    transport.in_flight().Accepted("sw-2");
    selection.request_id = "sw-2";
    selection.target = agent::QueuedSelection::Target::kModel;
    selection.value = "no-slash";
    REQUIRE(fixture.session->SubmitSelection(selection));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    answer.reset();
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_command_result()) answer = event.command_result();
    }
    REQUIRE(answer.has_value());
    CHECK(answer->request_id() == "sw-2");
    CHECK(answer->status() == v1::COMMAND_STATUS_ERROR);
    CHECK(transport.in_flight().Snapshot().empty());
}

TEST_CASE("two clients owing the same request_id are settled one answer at a time",
          "[session][resync]") {
    rpc::InFlightRequests owed;
    owed.Accepted("c-1");
    owed.Accepted("c-1");   // another client's counter
    owed.Answered("c-1");
    CHECK(owed.Snapshot() == std::vector<std::string>{"c-1"});
    owed.Answered("c-1");
    owed.Answered("c-1");   // a late second answer (a timed-out command finishing)
    CHECK(owed.Snapshot().empty());
}

// --- review fixes: teardown answers, pause, borrow, announcement order --------

namespace {

// Wraps the transport the wiring built and watches what passes through it.
class WatchingTransport : public agent::SessionTransport {
public:
    explicit WatchingTransport(std::shared_ptr<agent::SessionTransport> inner)
        : inner_(std::move(inner)) {}

    bool Publish(const agent::SessionEvent& event) override {
        if (const auto* queued = std::get_if<agent::TurnQueued>(&event);
            queued != nullptr && hold_queued) {
            // Held until its TurnStarted goes out or a bounded wait ends: a
            // worker that may publish before the queued event shows it here.
            const auto id = queued->turn_id;
            std::unique_lock lock(mu_);
            queued_publishing_ = true;
            cv_.notify_all();
            cv_.wait_for(lock, 1s, [this, id] { return started_ids_.contains(id); });
        }
        {
            std::lock_guard lock(mu_);
            if (const auto* queued = std::get_if<agent::TurnQueued>(&event)) {
                order_.push_back("queued " + std::to_string(queued->turn_id));
            } else if (const auto* started = std::get_if<agent::TurnStarted>(&event)) {
                order_.push_back("started " + std::to_string(started->turn_id));
                started_ids_.insert(started->turn_id);
            } else if (std::holds_alternative<agent::SessionEnded>(event)) {
                order_.push_back("ended");
            }
        }
        cv_.notify_all();
        return inner_->Publish(event);
    }
    void CancelPending() override { inner_->CancelPending(); }
    void ShutdownPending() override {
        inner_->ShutdownPending();
        if (throw_on_shutdown) throw std::runtime_error("broken transport");
    }
    void BindTurnCancelled(std::function<bool()> is_cancelled) override {
        inner_->BindTurnCancelled(std::move(is_cancelled));
    }
    void Close() override { inner_->Close(); }

    bool WaitQueuedPublishing(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mu_);
        return cv_.wait_for(lock, timeout, [this] { return queued_publishing_; });
    }
    std::vector<std::string> Order() {
        std::lock_guard lock(mu_);
        return order_;
    }

    bool hold_queued = false;
    bool throw_on_shutdown = false;

private:
    std::shared_ptr<agent::SessionTransport> inner_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool queued_publishing_ = false;
    std::set<std::uint64_t> started_ids_;
    std::vector<std::string> order_;
};

}  // namespace

TEST_CASE("a gate check still queued when the session ends is answered, not left waiting",
          "[session][teardown]") {
    // The waiter holds the job as well, so dropping the queue's copy breaks
    // no promise: the check must be answered explicitly.
    SessionFixture fixture;
    std::atomic<bool> started{false};
    fixture.tools_registry.Register(std::make_unique<testing::GatedTool>("gate", started));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("never"));
    fixture.Start();
    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));

    // Detached: a check that is never answered must fail this test, not
    // hang it on a future's destructor.
    auto answer = std::make_shared<std::promise<tools::SubjectVerdict>>();
    auto answered = answer->get_future();
    std::thread([session = fixture.session, answer] {
        answer->set_value(session->CheckPermission(tools::SubjectCheck{
            "mcp", tools::PermissionSubject{"signal", "ci/x"}, "signal ci/x",
            tools::PermissionMode::AlwaysAllow}));
    }).detach();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.session->QueuedWorkForTesting() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(fixture.session->QueuedWorkForTesting() == 1);

    fixture.session->Terminate();

    REQUIRE(answered.wait_for(5s) == std::future_status::ready);
    const auto verdict = answered.get();
    CHECK_FALSE(verdict.allowed);
    CHECK(verdict.why == "the session ended before the check ran");
}

TEST_CASE("cancelling a paused session drops the continuation the pause left owed",
          "[session][pause]") {
    SessionFixture fixture;
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("an unsolicited continuation"));
    fixture.Start();

    fixture.session->SubmitTurn("go");
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.provider->call_count() == 1);

    // Cancel beats pause, and what the pause owed goes with it: nothing runs,
    // not even at a later unpause -- the cancelled turn stays cancelled.
    fixture.session->Cancel();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK_FALSE(fixture.session->paused());
    fixture.session->SetPaused(true);
    fixture.session->SetPaused(false);
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(fixture.provider->call_count() == 1);
}

TEST_CASE("a teardown step that throws still joins the worker and ends the session",
          "[session][teardown]") {
    SessionFixture fixture;
    std::shared_ptr<WatchingTransport> watching;
    fixture.attach_stream = false;
    fixture.after_wiring = [&watching](agent::SessionParams& params) {
        watching = std::make_shared<WatchingTransport>(std::move(params.transport));
        watching->throw_on_shutdown = true;
        params.transport = watching;
    };
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    fixture.session->SubmitTurn("go");
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    REQUIRE_NOTHROW(fixture.session->Terminate());
    CHECK(fixture.session->terminated());
    // The terminal event still went out after the failed step.
    const auto order = watching->Order();
    REQUIRE_FALSE(order.empty());
    CHECK(order.back() == "ended");
}

TEST_CASE("a queued turn is announced before the worker can say it started",
          "[session][steering]") {
    // The worker pops the next turn the moment the running one ends, which
    // may be before its submitter has published TurnQueued: the wire must
    // still say "queued" first.
    SessionFixture fixture;
    std::shared_ptr<WatchingTransport> watching;
    fixture.attach_stream = false;
    fixture.after_wiring = [&watching](agent::SessionParams& params) {
        watching = std::make_shared<WatchingTransport>(std::move(params.transport));
        params.transport = watching;
    };
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("first done"));
    fixture.Script(testing::TextResponse("second done"));
    fixture.Start();

    fixture.session->SubmitTurn("first");
    REQUIRE(WaitForToolStarted(started));
    watching->hold_queued = true;
    // own_turn: queued behind the running turn, never steered into it.
    agent::QueuedTurn second;
    second.text = "second";
    second.own_turn = true;
    std::thread submitter([&] { fixture.session->SubmitTurnWithOverrides(second); });
    REQUIRE(watching->WaitQueuedPublishing(5s));
    tool_ptr->Release();
    submitter.join();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    std::vector<std::string> second_events;
    for (const auto& entry : watching->Order()) {
        if (entry.ends_with(" 2")) second_events.push_back(entry);
    }
    CHECK(second_events == std::vector<std::string>{"queued 2", "started 2"});
}

TEST_CASE("a borrowed turn that pauses continues under its borrow", "[session][pause]") {
    // The borrow ends with the turn's span (its destructor restores the
    // session's preset), but a paused turn is not over: the continuation
    // must run under the borrowed preset, not the session's own.
    testing::TempDir dir;
    std::ofstream(dir.path() / "settings.json") << "{\"default_model\": \"main/test-model\"}\n";
    std::ofstream(dir.path() / "providers.json")
        << R"({"providers":{"main":{"backend":"openai",)"
           R"("url":"http://localhost/v1","models":{"test-model":{}}}}})"
        << "\n";
    std::filesystem::create_directories(dir.path() / "agents");
    std::ofstream(dir.path() / "agents" / "test.md")
        << "---\nname: test\nmodel: main/test-model\n---\nsession body\n";
    std::ofstream(dir.path() / "agents" / "other.md")
        << "---\nname: other\nmodel: main/test-model\nplugins:\n  test: {enabled_tools: [gate]}\n"
           "---\nborrowed body\n";
    agent::AgentPresetRegistry registry(
        dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"));

    SessionFixture fixture(dir.path());
    fixture.preset_registry = &registry;
    fixture.preset = registry.Resolve("test");
    fixture.preset.tools.clear();  // Start offers every registered tool
    fixture.preset.run_mode = tools::PermissionRunMode::Normal;
    // The borrowed preset brings its own rules; an allowing checker answers
    // its ask for the gate tool.
    fixture.injected_checker = std::make_unique<testing::AlwaysAllowPermissionChecker>();
    std::atomic<bool> started{false};
    auto tool = std::make_unique<testing::GatedTool>("gate", started);
    auto* tool_ptr = tool.get();
    fixture.tools_registry.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "gate"));
    fixture.Script(testing::TextResponse("continued"));
    fixture.Start();

    agent::QueuedTurn borrowed;
    borrowed.text = "go";
    borrowed.agent_preset = "other";
    REQUIRE(fixture.session->SubmitTurnWithOverrides(borrowed));
    REQUIRE(WaitForToolStarted(started));
    fixture.session->SetPaused(true);
    tool_ptr->Release();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.provider->call_count() == 1);

    fixture.session->SetPaused(false);
    REQUIRE(WaitForCallCount(*fixture.provider, 2));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));

    const auto& requests = fixture.provider->requests();
    REQUIRE(requests[0].system.has_value());
    REQUIRE(requests[1].system.has_value());
    CHECK(requests[0].system->find("borrowed body") != std::string::npos);
    CHECK(requests[1].system->find("borrowed body") != std::string::npos);
    CHECK(requests[1].system->find("session body") == std::string::npos);
}

// --- Fluid model metadata: a live session takes its model's new limits ---

namespace {

// A discover entry whose listing the test rewrites, a catalog presets
// borrow, and a session running the listed model -- what CatalogWatch
// refreshes in production.
struct RefreshFixture {
    RefreshFixture() {
        std::ofstream(dir.path() / "settings.json") << R"({"default_model": "main/served"})";
        std::ofstream(dir.path() / "providers.json")
            << R"({"providers":{"main":{"backend":"openai","url":"http://localhost/v1",)"
               R"("discover":true}}})";
        std::filesystem::create_directories(dir.path() / "agents");
        std::ofstream(dir.path() / "agents" / "test.md")
            << "---\nname: test\nmodel: main/served\n---\nbody\n";
        catalog = std::make_unique<config::ProvidersConfig>(
            config::LoadProvidersConfig(dir.path() / "providers.json"));
        catalog->SetDiscoveryHook([this](const std::string&, const llm::ProviderConfig&) {
            std::lock_guard<std::mutex> lock(mtx);
            config::DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.ok = true;
            if (listed) {
                outcome.models = {llm::DiscoveredModel{"served", window,
                                                       nlohmann::json{{"price", price}}, cap}};
            }
            outcome.models.push_back(llm::DiscoveredModel{"other", 4096,
                                                          nlohmann::json::object(), 512});
            return outcome;
        });
        (void)catalog->RefreshDiscovery();  // the startup warm-up
        registry = std::make_unique<agent::AgentPresetRegistry>(
            dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"), *catalog);
    }

    // The listing the backend now serves, published as a refresh would.
    void Serve(std::int64_t new_window, int new_cap, int new_price) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            window = new_window;
            cap = new_cap;
            price = new_price;
        }
        (void)catalog->RefreshDiscovery();
    }

    // The listing stops naming the model.
    void Drop() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            listed = false;
        }
        (void)catalog->RefreshDiscovery();
    }

    testing::TempDir dir;
    std::mutex mtx;
    bool listed = true;
    std::int64_t window = 8192;
    int cap = 1024;
    int price = 1;
    std::unique_ptr<config::ProvidersConfig> catalog;
    std::unique_ptr<agent::AgentPresetRegistry> registry;
};

std::vector<std::int64_t> AnnouncedWindows(SessionFixture& fixture) {
    std::vector<std::int64_t> windows;
    for (const auto& event : fixture.DrainQueue()) {
        if (event.has_session_metadata()) {
            windows.push_back(event.session_metadata().context_window_tokens());
        }
    }
    return windows;
}

}  // namespace

TEST_CASE("an idle session takes its model's refreshed limits and listing, and says so",
          "[session][fluid_metadata]") {
    RefreshFixture catalog;
    SessionFixture fixture(catalog.dir.path());
    fixture.preset_registry = catalog.registry.get();
    fixture.preset = catalog.registry->Resolve("test");
    REQUIRE(fixture.preset.context_window_tokens == 8192);
    fixture.Script(testing::TextResponse("after"));
    fixture.Start();
    (void)fixture.DrainQueue();

    // Nothing changed for this model: the session is not even woken.
    fixture.session->RefreshModel();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    CHECK(AnnouncedWindows(fixture).empty());

    catalog.Serve(32768, 4096, 2);
    fixture.session->RefreshModel();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    const auto preset = fixture.session->preset_snapshot();
    CHECK(preset.context_window_tokens == 32768);
    CHECK(preset.max_tokens == 4096);
    REQUIRE(preset.model_listing != nullptr);
    CHECK(preset.model_listing->at("price") == 2);  // what a cost observer prices by
    CHECK(preset.model_ref.str() == "main/served");  // the same model, never moved
    // The status bar's figure moves with it.
    CHECK(AnnouncedWindows(fixture) == std::vector<std::int64_t>{32768});

    // The next request carries the new cap.
    REQUIRE(fixture.session->SubmitTurn("go"));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    REQUIRE(fixture.provider->requests().size() == 1);
    CHECK(fixture.provider->requests().back().max_tokens == 4096);
}

TEST_CASE("a model refresh waits for the turn in flight, which keeps the limits it started with",
          "[session][fluid_metadata]") {
    RefreshFixture catalog;
    SessionFixture fixture(catalog.dir.path());
    fixture.preset_registry = catalog.registry.get();
    fixture.preset = catalog.registry->Resolve("test");
    fixture.preset.tools.clear();  // Start offers every registered tool
    fixture.preset.permission_mode = testing::Rules({{"slow", tools::PermissionMode::Ask}});
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("slow"));
    fixture.Script(testing::ToolUseResponse("tu1", "slow"));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();
    auto& transport = testing::Transport(*fixture.session);

    REQUIRE(fixture.session->SubmitTurn("go"));
    const auto request_id = WaitForPermissionRequest(fixture);
    REQUIRE(request_id.has_value());  // mid-turn, between two requests

    catalog.Serve(32768, 4096, 2);
    fixture.session->RefreshModel();
    fixture.session->RefreshModel();  // coalesced: one refresh queued
    CHECK(fixture.session->preset_snapshot().context_window_tokens == 8192);

    REQUIRE(transport.pending().Resolve(
        *request_id, rpc::PermissionAnswer{tools::PermissionDecision::Allow, {}}));
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    // Both of the turn's requests went out under the cap it started with.
    REQUIRE(fixture.provider->requests().size() == 2);
    CHECK(fixture.provider->requests()[0].max_tokens == 1024);
    CHECK(fixture.provider->requests()[1].max_tokens == 1024);
    // Then the boundary: the new limits, announced once.
    CHECK(fixture.session->preset_snapshot().context_window_tokens == 32768);
    CHECK(fixture.session->preset_snapshot().max_tokens == 4096);
    CHECK(AnnouncedWindows(fixture) == std::vector<std::int64_t>{32768});
}

TEST_CASE("a listing that drops a session's model leaves the session on what it has",
          "[session][fluid_metadata]") {
    RefreshFixture catalog;
    SessionFixture fixture(catalog.dir.path());
    fixture.preset_registry = catalog.registry.get();
    fixture.preset = catalog.registry->Resolve("test");
    fixture.Start();
    (void)fixture.DrainQueue();

    // The cache no longer speaks for the model: no answer, not an answer
    // of "no window".
    catalog.Drop();
    fixture.session->RefreshModel();
    REQUIRE(fixture.session->WaitForIdleForTesting(5s));
    const auto preset = fixture.session->preset_snapshot();
    CHECK(preset.context_window_tokens == 8192);
    CHECK(preset.max_tokens == 1024);
    REQUIRE(preset.model_listing != nullptr);
    CHECK(preset.model_listing->at("price") == 1);
    CHECK(AnnouncedWindows(fixture).empty());
}

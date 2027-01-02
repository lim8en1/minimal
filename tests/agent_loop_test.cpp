#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "deadline.hpp"
#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/agent/agent_loop.hpp"
#include "minimal/agent/injection_queue.hpp"
#include "minimal/agent/request_builder.hpp"
#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/session_channels.hpp"
#include "minimal/common/notice_tags.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/agent/working_history.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/stop_code.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/tool_arguments.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/tools/tool_output_spill.hpp"
#include "structured_compaction.hpp"
#include "token_counters.hpp"
#include "skill_registry.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "skill_tool.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "background_registry.hpp"
#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"
#include "anthropic_request.hpp"

using namespace minimal;
using namespace minimal::testing;
using minimal::tools::PermissionRunMode;
using namespace std::chrono_literals;

namespace {

config::CompactionTriggerSettings FixedTrigger(std::int64_t tokens) {
    config::CompactionTriggerSettings trigger;
    trigger.kind = config::CompactionTriggerSettings::Kind::FixedTokens;
    trigger.tokens = tokens;
    return trigger;
}

config::CompactionTriggerSettings PercentTrigger(int percent) {
    config::CompactionTriggerSettings trigger;
    trigger.kind = config::CompactionTriggerSettings::Kind::PercentOfWindow;
    trigger.percent = percent;
    return trigger;
}

config::CompactionTriggerSettings BufferTrigger(std::int64_t buffer_tokens) {
    config::CompactionTriggerSettings trigger;
    trigger.kind = config::CompactionTriggerSettings::Kind::WindowBuffer;
    trigger.buffer_tokens = buffer_tokens;
    return trigger;
}

// Shared concurrency probe state: how many executions are inside execute()
// right now, and the high-water mark. The parallel-dispatch tests assert on
// `max`, so a regression to sequential dispatch fails a CHECK rather than
// deadlocking a barrier.
struct ConcurrencyCounter {
    std::atomic<int> inside{0};
    std::atomic<int> max{0};
    void Enter() {
        const int now = inside.fetch_add(1, std::memory_order_acq_rel) + 1;
        int seen = max.load(std::memory_order_relaxed);
        while (now > seen && !max.compare_exchange_weak(seen, now)) {}
    }
    void Exit() { inside.fetch_sub(1, std::memory_order_acq_rel); }
};

// A tool that tracks its own concurrency and optionally holds before returning.
// The hold is the rendezvous point: a test waiting for N concurrent executions
// spins with a deadline, so a concurrency regression degrades to a failed
// assertion (after the timeout) instead of a hung suite.
class ProbeTool : public tools::Tool {
public:
    ProbeTool(std::string name, std::shared_ptr<ConcurrencyCounter> counter,
              std::function<void()> hold)
        : hold_(std::move(hold)), counter_(std::move(counter)), name_(std::move(name)) {
        spec_.name = name_;
        spec_.definition.name = name_;
        spec_.definition.description = "concurrency probe";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext&) override {
        counter_->Enter();
        if (hold_) hold_();
        counter_->Exit();
        return {false, name_};
    }

    bool parallel_safe() const override { return parallel_safe_.load(); }

    std::atomic<bool> parallel_safe_{true};
    std::function<void()> hold_;

private:
    tools::ToolSpec spec_;
    std::shared_ptr<ConcurrencyCounter> counter_;
    std::string name_;
};

// One assistant message carrying SEVERAL tool_use blocks -- the shape parallel
// dispatch exists for.
llm::ChatResponse MultiToolUseResponse(
    std::initializer_list<std::pair<std::string, std::string>> calls) {
    llm::ChatResponse response;
    for (auto& [id, name] : calls) {
        response.content.push_back(
            llm::ToolUseBlock{std::move(id), std::move(name), nlohmann::json::object()});
    }
    response.stop_reason = llm::StopReason::ToolUse;
    response.usage.input_tokens = 10;
    response.usage.output_tokens = 5;
    return response;
}

const llm::ToolResultBlock& ResultOf(const llm::Message& message, std::size_t index) {
    return std::get<llm::ToolResultBlock>(message.content[index]);
}

// Throws on the Nth call to Append (1-based); every other call behaves like
// the base fake. Local to one test: Harness::store is a fixed
// InMemoryHistoryStore value member many other tests depend on, so a
// store-failure test builds its own AgentLoop rather than widening the
// shared fixture for one case.
class ThrowsOnAppendN : public testing::InMemoryHistoryStore {
public:
    explicit ThrowsOnAppendN(int throw_on_call) : throw_on_call_(throw_on_call) {}
    void Append(const llm::Message& message, std::optional<int> output_tokens,
                const session::MessageAttribution& attribution) override {
        if (++calls_ == throw_on_call_) {
            throw std::runtime_error("simulated store failure");
        }
        InMemoryHistoryStore::Append(message, output_tokens, attribution);
    }

private:
    int throw_on_call_;
    int calls_ = 0;
};

// Assembles the loop and everything it needs. Members are declared in
// destruction-safe order: the loop refers to the others, so it is destroyed
// first.
struct Harness {
    // The session's project root: a cut tool result spills under it
    // (.minimal/tool-output), which must never land in the source tree.
    testing::TempDir project;
    // Skill support for tier-2 coverage of the lazy-load path. Declared first so
    // they are destroyed LAST: the registry below owns a SkillTool that holds a
    // reference into `skills`.
    std::unique_ptr<testing::TempDir> skill_arena;
    std::unique_ptr<skills::SkillRegistry> skills;

    FakeLlmProvider provider;
    tools::ToolRegistry registry;
    AlwaysAllowPermissionChecker checker;
    // When set, the executor is built over this checker instead of `checker`.
    std::unique_ptr<tools::PermissionChecker> checker_override;
    // When set, the tool lifecycle sink throws: the containment guard around
    // execute_one's wire events is what keeps that from killing the tool call
    // (and, on a pool worker, the process).
    bool throwing_lifecycle_sink = false;
    // The policy the executor resolves with. Unset: every tool registered by
    // Build() time is allowed; a test wanting prompts sets it (an empty
    // policy asks for every tool).
    std::optional<tools::PermissionPolicy> executor_policy;
    InMemoryHistoryStore store;
    // Set before Build(): the session's background-work wiring the way
    // BuildSessionSinks makes it -- task events tracked, results staged on
    // the channels' injection queue, running_tasks read from it. Each poll
    // of the loop's wait before its last round (started_tasks) first runs
    // `before_running_poll`, then shows `on_running_poll` the tasks still
    // running, on the loop's thread. Declared before the loop,
    // which reads them, so they outlive it.
    std::shared_ptr<agent::SessionChannels> channels;
    std::function<void()> before_running_poll;
    std::function<void(const std::vector<tools::RunningBackgroundTask>&)> on_running_poll;
    std::shared_ptr<const void> lifetime = std::make_shared<char>(0);
    // UseCut's strategy; declared before the loop, which resolves against it.
    agent::CompactionStrategyRegistry own_strategies;
    std::unique_ptr<tools::ToolExecutor> executor;
    std::unique_ptr<agent::AgentLoop> loop;
    std::vector<llm::StreamEvent> seen_events;
    std::vector<agent::CompactionEvent> compaction_events;
    std::vector<agent::ProviderRetry> retries;
    // Pushed from tool workers (parallel dispatch): guarded.
    std::mutex sink_mu;
    std::vector<agent::ToolLifecycleEvent> lifecycle_events;
    std::vector<tools::BackgroundTaskEvent> task_events;
    // Atomic because the backoff test flips it from the main thread while the
    // loop polls it mid-sleep; every other test sets it from the same thread.
    std::atomic<bool> cancel_flag{false};
    // The run identity round gates see (SessionContext); set before Build().
    std::string root_session_id;
    nlohmann::json run_options = nlohmann::json::object();
    // What a preset's compaction_strategy: resolves against; null skips it.
    const agent::CompactionStrategyRegistry* compaction_strategies = nullptr;
    // The pause probe the loop polls at its top; tests raise it to model
    // Session::SetPaused.
    std::atomic<bool> pause_flag{false};

    // A strategy cutting with `cut` (and the built-in summarizer), named as
    // `config`'s settings-level one -- how main.cpp selects settings.json's.
    // Call before Build().
    void UseCut(agent::LoopConfig& config, agent::CutSelector cut) {
        agent::CompactionStrategy strategy;
        strategy.cut_selector = std::move(cut);
        strategy.summarize = agent::compact_messages;
        REQUIRE(own_strategies.Register("test-cut", std::move(strategy)));
        compaction_strategies = &own_strategies;
        config.compaction_strategy = "test-cut";
    }

    FakeTool& AddTool(std::string name) {
        auto owned = std::make_unique<FakeTool>(std::move(name));
        FakeTool* raw = owned.get();
        registry.Register(std::move(owned));
        return *raw;
    }

    ProbeTool& AddProbe(std::string name, std::shared_ptr<ConcurrencyCounter> counter,
                        std::function<void()> hold = {}) {
        auto owned =
            std::make_unique<ProbeTool>(std::move(name), std::move(counter), std::move(hold));
        ProbeTool* raw = owned.get();
        registry.Register(std::move(owned));
        return *raw;
    }

    // Registers a real SkillTool over the given skills (name -> body). Call
    // before Build().
    void EnableSkills(const std::vector<std::pair<std::string, std::string>>& bodies) {
        skill_arena = std::make_unique<testing::TempDir>();
        for (const auto& [name, body] : bodies) {
            const auto dir = skill_arena->path() / "skills" / name;
            std::filesystem::create_directories(dir);
            std::ofstream(dir / "SKILL.md") << "---\nname: " << name
                                            << "\ndescription: test skill\n---\n" << body;
        }
        skills = std::make_unique<skills::SkillRegistry>(
            skills::SkillRegistry::Load(skill_arena->path()));
        registry.Register(std::make_unique<skills::SkillTool>(*skills));
    }

    void Build(agent::AgentPreset preset = {}, agent::LoopConfig config = {},
               agent::Compactor compactor = {}, agent::ResumeSeed seed = {},
               std::string project_context = {}) {
        if (preset.tools.empty()) preset.tools = registry.PermissionKeys();
        if (preset.provider.model_name.empty()) preset.provider.model_name = "test-model";
        preset.permission_mode = AllowAllPolicy(registry);

        executor = std::make_unique<tools::ToolExecutor>(registry,
                                                         checker_override ? *checker_override
                                                                          : checker,
                                                         executor_policy
                                                             ? *executor_policy
                                                             : AllowAllPolicy(registry),
                                                         tools::PermissionModels{},
                                                         PermissionRunMode::Normal);
        agent::SessionContext session{common::DefaultLogger()};
        session.session_id = "s1";
        session.project_root = project.path();
        session.root_session_id = root_session_id;
        session.run_options = run_options;
        if (throwing_lifecycle_sink) {
            session.tool_lifecycle_sink = [](const agent::ToolLifecycleEvent&) {
                throw std::runtime_error("simulated sink failure");
            };
        } else {
            session.tool_lifecycle_sink = [this](const agent::ToolLifecycleEvent& event) {
                std::lock_guard lock(sink_mu);
                lifecycle_events.push_back(event);
            };
        }
        session.task_event_sink = [this](const tools::BackgroundTaskEvent& event) {
            if (channels) channels->TrackTask(event);
            std::lock_guard lock(sink_mu);
            task_events.push_back(event);
        };
        if (channels) {
            session.injections =
                std::shared_ptr<agent::InjectionQueue>(channels, &channels->injections);
            session.injection_sink = [channels = channels](llm::Message message) {
                return channels->injections.Push(std::move(message));
            };
            session.session_lifetime = lifetime;
            session.running_tasks = [channels = channels] { return channels->RunningTasks(); };
            session.started_tasks = [this] {
                if (before_running_poll) before_running_poll();
                auto started = channels->StartedTasks();
                if (on_running_poll) {
                    std::vector<tools::RunningBackgroundTask> running;
                    for (const auto& entry : started) {
                        if (!entry.ended) running.push_back(entry.task);
                    }
                    on_running_poll(running);
                }
                return started;
            };
            session.clear_started_tasks = [channels = channels] { channels->ClearStartedTasks(); };
        }
        session.compaction_sink = [this](const agent::CompactionEvent& event) {
            compaction_events.push_back(event);
        };
        session.retry_sink = [this](const agent::ProviderRetry& retry) {
            retries.push_back(retry);
        };

        // A session counts with the estimate counter out of the box; a test
        // about the unknown state says token_counter "".
        if (config.token_counters == nullptr) config.token_counters = &testing::EstimateTokenCounters();
        loop = std::make_unique<agent::AgentLoop>(
            provider, *executor, registry, store, std::move(preset), config, std::move(session),
            [this] { return cancel_flag.load(); },
            [this] { return pause_flag.load(); },
            [this](const llm::StreamEvent& e) {
                seen_events.push_back(e);
                return !cancel_flag.load();
            },
            std::move(compactor), std::move(seed), std::move(project_context),
            compaction_strategies);
    }
};

}  // namespace

namespace {

// Starts "background work": reports one task event without naming itself,
// and describes its call through Tool::Summary.
class BackgroundStarterTool : public testing::FakeTool {
public:
    BackgroundStarterTool() : FakeTool("starter") {}
    std::string Summary(const nlohmann::json& input) const override {
        return "> " + input.value("what", std::string("?"));
    }
    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        tools::BackgroundTaskEvent event;
        event.tool_use_id = ctx.tool_use_id;
        event.command = "job";
        if (ctx.emit_task_event) ctx.emit_task_event(event);
        return FakeTool::execute(input, ctx);
    }
};

}  // namespace

TEST_CASE("core stamps the invoking tool on its task events and carries its Summary",
          "[agent_loop][background]") {
    Harness h;
    h.registry.Register(std::make_unique<BackgroundStarterTool>());
    h.provider.PushResponse(ToolUseResponse("tu1", "starter", {{"what", "build"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    h.loop->RunTurn(UserText("go"));

    REQUIRE(h.task_events.size() == 1);
    CHECK(h.task_events[0].tool_name == "starter");
    REQUIRE_FALSE(h.lifecycle_events.empty());
    CHECK(h.lifecycle_events[0].summary == "> build");
}

TEST_CASE("a failed call's persisted result carries the tool's Summary",
          "[agent_loop][tool_summary]") {
    // A failed (or denied) result has no display payload; without the
    // summary the client's row could only show the raw input JSON.
    Harness h;
    auto tool = std::make_unique<BackgroundStarterTool>();
    tool->set_is_error(true);
    h.registry.Register(std::move(tool));
    h.provider.PushResponse(ToolUseResponse("tu1", "starter", {{"what", "build"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    h.loop->RunTurn(UserText("go"));

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    CHECK(result->is_error);
    CHECK(result->summary == "> build");
}

TEST_CASE("a single turn ends and persists user + assistant", "[agent_loop]") {
    Harness h;
    h.provider.PushResponse(TextResponse("hello"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.final_text == "hello");
    CHECK(result.provider_calls == 1);
    REQUIRE(h.store.messages.size() == 2);
    CHECK(h.store.messages[0].role == llm::Role::User);
    CHECK(h.store.messages[1].role == llm::Role::Assistant);
}

TEST_CASE("a pause raised before the turn stops it at the loop top, seed persisted",
          "[agent_loop][pause]") {
    Harness h;
    h.provider.PushResponse(TextResponse("never requested"));
    h.Build();
    h.pause_flag = true;

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(result.stop_reason == llm::StopReason::Paused);
    CHECK(h.provider.call_count() == 0);       // no provider call while paused
    REQUIRE(h.store.messages.size() == 1);     // the user's seed is not lost
    CHECK(h.store.messages[0].role == llm::Role::User);
}

TEST_CASE("a pause landing mid-round lets the round finish, then stops before the next call",
          "[agent_loop][pause]") {
    Harness h;
    auto counter = std::make_shared<ConcurrencyCounter>();
    h.AddProbe("probe", counter, [&h] { h.pause_flag = true; });
    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.provider.PushResponse(TextResponse("must not be requested yet"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Paused);
    CHECK(h.provider.call_count() == 1);
    // The in-flight round is paired and persisted: seed, tool_use, tool_result.
    REQUIRE(h.store.messages.size() == 3);
    CHECK(h.store.messages[2].role == llm::Role::User);
}

TEST_CASE("steering is open only while a turn runs, closed again on every exit",
          "[agent_loop][steering]") {
    Harness h;
    auto counter = std::make_shared<ConcurrencyCounter>();
    std::atomic<bool> open_mid_round{false};
    h.AddProbe("probe", counter, [&] { open_mid_round = h.loop->OpenToSteering(); });
    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    CHECK_FALSE(h.loop->OpenToSteering());
    h.loop->RunTurn(UserText("go"));
    CHECK(open_mid_round.load());                 // open once the seed is in the history
    CHECK_FALSE(h.loop->OpenToSteering());        // closed after a normal exit

    // ...and after an exit by exception (a non-retryable provider error).
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::AuthError, "denied", 401));
    CHECK_THROWS_AS(h.loop->RunTurn(UserText("again")), llm::LlmError);
    CHECK_FALSE(h.loop->OpenToSteering());
}

TEST_CASE("HistoryUnanswered tracks who owes a reply", "[agent_loop]") {
    using agent::UnansweredTail;
    Harness h;
    h.provider.PushResponse(TextResponse("answered"));
    h.Build();

    CHECK(h.loop->HistoryUnanswered() == UnansweredTail::kNone);  // empty history
    h.loop->RunTurn(UserText("hi"));
    CHECK(h.loop->HistoryUnanswered() == UnansweredTail::kNone);  // the model had the last word

    // The wake path flushes the injections into the history and then asks the
    // provider, which has no reply scripted and throws -- leaving them
    // unanswered, exactly the state being probed.
    SECTION("a background result is an unanswered notice") {
        h.loop->PushInjectedMessage(llm::MakeTaskResultMessage("tu-bg", true, "[exit status: 3]"));
        CHECK_THROWS(h.loop->RunTurn());
        CHECK(h.loop->HistoryUnanswered() == UnansweredTail::kNotice);
    }
    SECTION("a steering message is unanswered user text") {
        h.loop->PushInjectedMessage(UserText("steered too late"));
        CHECK_THROWS(h.loop->RunTurn());
        CHECK(h.loop->HistoryUnanswered() == UnansweredTail::kUserText);
    }
    SECTION("a result flushed after a steering message does not hide the prompt") {
        h.loop->PushInjectedMessage(UserText("steered too late"));
        h.loop->PushInjectedMessage(llm::MakeTaskResultMessage("tu-bg", false, "ok"));
        CHECK_THROWS(h.loop->RunTurn());
        CHECK(h.loop->HistoryUnanswered() == UnansweredTail::kUserText);
    }
}

TEST_CASE("a store failure flushing injections after the turn keeps the finished turn",
          "[agent_loop]") {
    // The trailing flush ran unguarded: a throw there replaced a completed
    // turn with a failed one and dropped its answer.
    Harness h;
    h.provider.PushResponseDuring(TextResponse("answered"), [&h] {
        h.loop->PushInjectedMessage(UserText("arrived mid-turn"));
    });
    h.Build();
    h.store.fail_append_at = 2;  // seed (0), answer (1), then the injection

    const auto result = h.loop->RunTurn(UserText("go"));
    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(h.store.messages.size() == 2);
    CHECK(llm::TextOf(h.store.messages[1]) == "answered");
}

TEST_CASE("the loop's own reminders are not an unanswered tail", "[agent_loop]") {
    // Under wake_on_injection a trailing notice wakes a seedless turn: one
    // the loop wrote itself (a final round whose request failed) would wake
    // a turn for nothing anybody asked.
    SECTION("a final-round reminder left last, after a tool round") {
        Harness h;
        h.AddTool("read");
        h.provider.PushResponse(ToolUseResponse("tu0", "read"));
        agent::AgentPreset preset;
        preset.steps = 2;
        h.Build(preset, agent::LoopConfig{});
        CHECK_THROWS(h.loop->RunTurn(UserText("go")));   // the final round has no reply
        REQUIRE(llm::TextOf(h.store.messages.back()).starts_with(common::kFinalRoundTag));
        CHECK(h.loop->HistoryUnanswered() == agent::UnansweredTail::kNone);
    }
    SECTION("an empty user row") {
        Harness h;
        h.provider.PushResponse(TextResponse("answered"));
        h.Build();
        h.loop->RunTurn(UserText("hi"));
        h.loop->PushInjectedMessage(llm::Message{llm::Role::User, {}});
        CHECK_THROWS(h.loop->RunTurn());
        CHECK(h.loop->HistoryUnanswered() == agent::UnansweredTail::kNone);
    }
}

TEST_CASE("a tool round's own results are not an unanswered tail", "[agent_loop]") {
    // A turn a tool ends (submit_result) stops on its tool results with a
    // natural EndTurn: those answer the model's call, and must not read as
    // something it owes a reply to.
    Harness h;
    auto counter = std::make_shared<ConcurrencyCounter>();
    h.AddProbe("probe", counter, [] {});
    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.Build();

    CHECK_THROWS(h.loop->RunTurn(UserText("go")));  // no reply scripted after the round
    REQUIRE(h.store.messages.back().role == llm::Role::User);
    CHECK(h.loop->HistoryUnanswered() == agent::UnansweredTail::kNone);
}

TEST_CASE("every request the loop builds carries the harness session id",
          "[agent_loop][session_id]") {
    // The provider-side emission decides on/off per entry (parameters), but
    // the DECISION needs the value on the request: an opted-in OpenRouter
    // entry gets its whole session -- every tool round and retry alike --
    // pinned to one sticky-routing key.
    Harness h;
    h.provider.PushResponse(TextResponse("hello"));
    h.Build();

    (void)h.loop->RunTurn(UserText("hi"));

    REQUIRE(h.provider.requests().size() == 1);
    CHECK(h.provider.requests().front().session_id == "s1");
}

TEST_CASE("assistant rows are attributed to the effective preset; others are not",
          "[agent_loop][attribution]") {
    Harness h;
    h.provider.PushResponse(TextResponse("first"));
    h.provider.PushResponse(TextResponse("second"));
    agent::AgentPreset preset;
    preset.key = "build";
    preset.name = "Build (display)";  // the key is what a row records
    preset.model_ref = minimal::common::ModelRef{"anthropic", "sonnet-4-5"};
    h.Build(preset);

    h.loop->RunTurn(UserText("one"));
    // What Session does for /agent, /model and a per-turn borrow alike.
    agent::AgentPreset borrowed = preset;
    borrowed.key = "plan";
    borrowed.name = "Plan (display)";
    borrowed.model_ref = minimal::common::ModelRef{"openai", "gpt-5"};
    h.loop->SetPreset(borrowed);
    h.loop->RunTurn(UserText("two"));

    REQUIRE(h.store.attributions.size() == 4);
    CHECK(h.store.attributions[0].agent_preset.empty());   // user
    CHECK(h.store.attributions[0].model.empty());
    CHECK(h.store.attributions[1].agent_preset == "build");
    CHECK(h.store.attributions[1].model == "anthropic/sonnet-4-5");
    CHECK(h.store.attributions[2].agent_preset.empty());   // user
    CHECK(h.store.attributions[3].agent_preset == "plan");
    CHECK(h.store.attributions[3].model == "openai/gpt-5");
}

TEST_CASE("an unset model ref is attributed as unknown, not as \"/\"",
          "[agent_loop][attribution]") {
    Harness h;
    h.provider.PushResponse(TextResponse("hello"));
    h.Build();
    h.loop->RunTurn(UserText("hi"));
    REQUIRE(h.store.attributions.size() == 2);
    CHECK(h.store.attributions[1].model.empty());
}

TEST_CASE("a tool call round-trips and the loop continues", "[agent_loop]") {
    Harness h;
    auto& tool = h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu1", "read", {{"path", "a.txt"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("read it"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.provider_calls == 2);
    CHECK(tool.calls.size() == 1);
    // user, assistant(tool_use), user(tool_result), assistant(text)
    REQUIRE(h.store.messages.size() == 4);
    CHECK(h.store.messages[2].role == llm::Role::User);
    CHECK(std::holds_alternative<llm::ToolResultBlock>(h.store.messages[2].content.front()));
}

TEST_CASE("tool results are persisted before the next provider call", "[agent_loop]") {
    // Mid-turn persistence is the point: a crash between tool calls must not
    // lose completed work, and scrollback must see results while the turn runs.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    h.loop->RunTurn(UserText("go"));

    // The tool_result message exists in the store, not only in the final history.
    bool found = false;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (std::holds_alternative<llm::ToolResultBlock>(block)) found = true;
        }
    }
    CHECK(found);
}

TEST_CASE("a store failure committing a tool round leaves history_ without an orphan",
          "[agent_loop][invariant]") {
    // A tool round's assistant message (carrying tool_use) is held until its
    // results exist and then committed WITH them (HistoryStore::AppendRound).
    // If that commit throws, nothing of the round reaches history_, so there is
    // no orphaned tool_use to 400 every later turn and nothing to repair. The
    // ORIGINAL exception still propagates (Session::RunOneTurn catches it and
    // keeps the session alive).
    testing::FakeLlmProvider provider;
    provider.PushResponse(testing::ToolUseResponse("tu1", "read"));
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<testing::FakeTool>("read"));
    testing::AlwaysAllowPermissionChecker checker;
    tools::ToolExecutor executor(registry, checker, testing::AllowAllPolicy(registry),
                                 tools::PermissionModels{}, PermissionRunMode::Normal);

    // Append #1 is the seed user message ("go"); the round commit then goes
    // through HistoryStore::AppendRound, whose default (this fake is not a
    // transactional store) is two Appends: #2 the assistant message, #3 the
    // results message -- which throws.
    ThrowsOnAppendN store(/*throw_on_call=*/3);

    agent::AgentPreset preset;
    preset.tools = registry.PermissionKeys();
    preset.provider.model_name = "test-model";
    preset.permission_mode = testing::AllowAllPolicy(registry);
    agent::SessionContext session{common::DefaultLogger()};
    session.session_id = "s1";
    session.project_root = ".";

    agent::AgentLoop loop(
        provider, executor, registry, store, preset, agent::LoopConfig{}, std::move(session),
        [] { return false; }, [] { return false; }, [](const llm::StreamEvent&) { return true; }, agent::Compactor{});

    // Manual catch, not CHECK_THROWS_WITH: this must be the ORIGINAL
    // exception, not one from the repair attempt's own store call, and
    // asserting the exact message is what proves that.
    bool threw = false;
    try {
        loop.RunTurn(testing::UserText("go"));
    } catch (const std::runtime_error& error) {
        threw = true;
        CHECK(std::string(error.what()) == "simulated store failure");
    }
    REQUIRE(threw);

    // history_ holds only the seed: the round was never added, so no tool_use
    // is left unanswered.
    const auto& history = loop.history();
    REQUIRE(history.size() == 1);
    CHECK(history.front().role == llm::Role::User);
}

TEST_CASE("a result over max_tool_result_bytes is truncated with a visible marker",
         "[agent_loop][invariant]") {
    // The output-side mirror of the input ceiling: applied uniformly at the
    // one call site every tool's result passes through (Execute()), so it
    // covers MCP tools and third-party plugin tools too, not just core's own
    // bash/read caps.
    Harness h;
    auto owned = std::make_unique<FakeTool>("big", std::string(500, 'x'));
    FakeTool* tool = owned.get();
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "big"));
    h.provider.PushResponse(TextResponse("done"));

    agent::LoopConfig config;
    config.max_tool_result_bytes = 100;
    h.Build({}, config);

    h.loop->RunTurn(UserText("go"));
    CHECK(tool->calls.size() == 1);

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    REQUIRE(result->content.size() == 1);
    const auto& text = std::get<llm::TextBlock>(result->content.front()).text;
    CHECK(text.size() < 500);
    CHECK(text.rfind("xxx", 0) == 0);   // the kept prefix
    CHECK(text.find("bytes omitted") != std::string::npos);
    CHECK_FALSE(result->is_error);   // truncation is not a refusal
}

TEST_CASE("a result at or under max_tool_result_bytes is untouched",
         "[agent_loop][invariant]") {
    Harness h;
    auto owned = std::make_unique<FakeTool>("small", std::string(50, 'x'));
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "small"));
    h.provider.PushResponse(TextResponse("done"));

    agent::LoopConfig config;
    config.max_tool_result_bytes = 100;
    h.Build({}, config);

    h.loop->RunTurn(UserText("go"));

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    REQUIRE(result->content.size() == 1);
    CHECK(std::get<llm::TextBlock>(result->content.front()).text == std::string(50, 'x'));
}

TEST_CASE("the result ceiling is a share of the context window, in bytes at 2 per token",
          "[agent_loop][invariant]") {
    // Regression: the window's TOKEN count was used as a BYTE cap, so a 1M
    // window let one result take a megabyte -- the whole window or more.
    // 10% of 1M tokens at 2 bytes/token is 200,000 bytes.
    Harness h;
    std::string big;
    big.reserve(300000);
    for (int i = 0; big.size() < 300000; ++i) big += "row " + std::to_string(i) + "\n";
    auto owned = std::make_unique<FakeTool>("big", big);
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "big"));
    h.provider.PushResponse(TextResponse("done"));

    agent::AgentPreset preset;
    preset.context_window_tokens = 1000000;
    h.Build(std::move(preset), agent::LoopConfig{});
    h.loop->RunTurn(UserText("go"));

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    const auto& text = std::get<llm::TextBlock>(result->content.front()).text;
    const auto note = text.find("[Output cut to 200000 of ");
    REQUIRE(note != std::string::npos);
    CHECK(note < 200000 + 64);
    CHECK(text.rfind("row 0\n", 0) == 0);                       // the start
    CHECK(text.find(big.substr(big.size() - 40)) != std::string::npos);  // and the end
    // The whole result is spilled under the session's project root.
    std::ifstream spill(h.project.path() / ".minimal/tool-output/s1/tu1.result.txt",
                        std::ios::binary);
    const std::string spilled((std::istreambuf_iterator<char>(spill)),
                              std::istreambuf_iterator<char>());
    CHECK(spilled == big);
}

TEST_CASE("a tiny window still leaves the floor for a result", "[agent_loop][invariant]") {
    Harness h;
    auto owned = std::make_unique<FakeTool>("big", std::string(10000, 'x'));
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "big"));
    h.provider.PushResponse(TextResponse("done"));

    agent::AgentPreset preset;
    preset.context_window_tokens = 1000;  // 10% = 100 tokens = 200 bytes: under the floor
    h.Build(std::move(preset), agent::LoopConfig{});
    h.loop->RunTurn(UserText("go"));

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    CHECK(std::get<llm::TextBlock>(result->content.front()).text.find("[Output cut to 4096 of 10000") !=
          std::string::npos);
}

TEST_CASE("a result cut again names the tool's own full-output file, not the cut copy",
          "[agent_loop][invariant]") {
    // Regression: bash saves its whole stream to <id>.txt and returns a cut
    // that names it. The ceiling cut that again and saved its own, already
    // cut input to <id>.result.txt, naming that "the full output".
    struct SpillingTool : FakeTool {
        explicit SpillingTool(std::string full) : FakeTool("spilling"), full(std::move(full)) {}
        tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
            auto spill = tools::ToolOutputSpill::For(ctx);
            return tools::ToolResult{false, tools::CapWithSpill(full, 20000, spill)};
        }
        std::string full;
    };
    std::string big;
    for (int i = 0; big.size() < 100000; ++i) big += "row " + std::to_string(i) + "\n";
    Harness h;
    h.registry.Register(std::make_unique<SpillingTool>(big));
    h.provider.PushResponse(ToolUseResponse("tu1", "spilling"));
    h.provider.PushResponse(TextResponse("done"));

    agent::LoopConfig config;
    config.max_tool_result_bytes = 8000;
    config.max_tool_result_window_percent = 0;
    h.Build(agent::AgentPreset{}, config);
    h.loop->RunTurn(UserText("go"));

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    const auto& text = std::get<llm::TextBlock>(result->content.front()).text;
    CHECK(text.find("[Output cut to 8000 of ") != std::string::npos);
    CHECK(text.find(".minimal/tool-output/s1/tu1.txt") != std::string::npos);
    CHECK(text.find("tu1.result.txt") == std::string::npos);
    const auto dir = h.project.path() / ".minimal/tool-output/s1";
    CHECK_FALSE(std::filesystem::exists(dir / "tu1.result.txt"));
    std::ifstream spill(dir / "tu1.txt", std::ios::binary);
    const std::string spilled((std::istreambuf_iterator<char>(spill)),
                              std::istreambuf_iterator<char>());
    CHECK(spilled == big);
}

namespace {
const llm::ToolResultBlock* LastToolResult(const InMemoryHistoryStore& store) {
    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    return result;
}
}  // namespace

TEST_CASE("a display payload under max_tool_display_bytes is persisted as-is",
         "[agent_loop][display]") {
    Harness h;
    auto owned = std::make_unique<FakeTool>("t", "text");
    owned->set_display({{"kind", "process"}, {"command", "ls"}});
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "t"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, agent::LoopConfig{});

    h.loop->RunTurn(UserText("go"));

    const auto* result = LastToolResult(h.store);
    REQUIRE(result != nullptr);
    CHECK(result->display.at("kind") == "process");
}

TEST_CASE("a display payload over max_tool_display_bytes is dropped whole, text kept",
         "[agent_loop][display][invariant]") {
    Harness h;
    auto owned = std::make_unique<FakeTool>("t", "text");
    owned->set_display({{"kind", "file"}, {"lines", std::string(500, 'x')}});
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "t"));
    h.provider.PushResponse(TextResponse("done"));
    agent::LoopConfig config;
    config.max_tool_display_bytes = 100;
    h.Build({}, config);

    h.loop->RunTurn(UserText("go"));

    const auto* result = LastToolResult(h.store);
    REQUIRE(result != nullptr);
    CHECK(result->display.is_null());
    CHECK(std::get<llm::TextBlock>(result->content.front()).text == "text");
}

// Records the operator's limits each call gets on its context.
class LimitsProbe : public tools::Tool {
public:
    LimitsProbe() {
        spec_.name = "limits";
        spec_.definition.name = "limits";
        spec_.definition.description = "records its context's limits";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        auto_detach = ctx.auto_detach;
        max_runtime = ctx.max_runtime;
        return {.content_text = "ok"};
    }
    std::chrono::milliseconds auto_detach{-1};
    std::chrono::milliseconds max_runtime{-1};

private:
    tools::ToolSpec spec_;
};

TEST_CASE("every tool call carries the operator's auto-detach wait and runtime cap",
          "[agent_loop][tool_limits]") {
    // settings.json tools.auto_detach_s and tools.max_runtime_s reach the
    // tools that run processes through the loop's config, call by call.
    Harness h;
    auto owned = std::make_unique<LimitsProbe>();
    auto* probe = owned.get();
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "limits"));
    h.provider.PushResponse(TextResponse("done"));
    agent::LoopConfig config;
    config.tool_auto_detach = std::chrono::seconds(7);
    config.tool_max_runtime = std::chrono::hours(3);
    h.Build({}, config);

    h.loop->RunTurn(UserText("go"));

    CHECK(probe->auto_detach == std::chrono::seconds(7));
    CHECK(probe->max_runtime == std::chrono::hours(3));
    // The defaults: two minutes, and 48 hours.
    CHECK(agent::LoopConfig{}.tool_auto_detach == std::chrono::minutes(2));
    CHECK(agent::LoopConfig{}.tool_max_runtime == std::chrono::hours(48));
}

// A turn-ending tool that records whether its round was the last.
class RoundProbe : public tools::Tool {
public:
    RoundProbe() {
        spec_.name = "submit";
        spec_.definition.name = "submit";
        spec_.definition.description = "ends the turn";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    bool ends_turn() const override { return true; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        final_round.push_back(ctx.final_round);
        tools::ToolResult result{.content_text = "ok"};
        result.turn_result = nlohmann::json(1);
        return result;
    }
    std::vector<bool> final_round;

private:
    tools::ToolSpec spec_;
};

TEST_CASE("a turn-ending call is told when its round is the bounded turn's last",
          "[agent_loop][tool_choice]") {
    for (const int max_turns : {0, 1}) {
        INFO("max_turns " << max_turns);
        Harness h;
        auto owned = std::make_unique<RoundProbe>();
        auto* probe = owned.get();
        h.registry.Register(std::move(owned));
        h.provider.PushResponse(ToolUseResponse("tu1", "submit"));
        agent::AgentPreset preset;
        preset.tool_choice = agent::PresetToolChoice::Final;
        h.Build(preset, agent::LoopConfig{.max_turns = max_turns});
        const auto result = h.loop->RunTurn(UserText("go"));
        REQUIRE(result.turn_result.has_value());
        REQUIRE(probe->final_round.size() == 1);
        // Only on the last round of a bounded turn.
        CHECK(probe->final_round.front() == (max_turns == 1));
    }
}

// --- the turn's background work, before its last round -------------------------

namespace {

// Starts one background task the way every producer does (bash after its
// foreground wait, python, a subagent started without waiting): the call
// returns an ack, the task reports STARTED, and Finish() later stages the
// result and THEN reports the end -- the producer contract
// (ToolContext::schedule_injection).
class BackgroundJobTool : public tools::Tool {
public:
    BackgroundJobTool(std::string name, std::string task_id) : task_id_(std::move(task_id)) {
        spec_.name = std::move(name);
        spec_.definition.name = spec_.name;
        spec_.definition.description = "starts background work";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        std::lock_guard lock(mu_);
        emit_ = ctx.emit_task_event;
        stage_ = ctx.schedule_injection;
        tool_use_id_ = ctx.tool_use_id;
        emit_(Event(tools::BackgroundTaskEvent::State::kStarted));
        tools::ToolResult result;
        result.content_text = "still running as task " + task_id_;
        return result;
    }
    void Finish(const std::string& text) {
        Stage(text);
        End();
    }
    // A producer's two steps, apart: the result is staged first, the end
    // reported after it.
    void End() {
        std::lock_guard lock(mu_);
        emit_(Event(tools::BackgroundTaskEvent::State::kCompleted));
    }
    void Stage(const std::string& text) {
        std::lock_guard lock(mu_);
        stage_(llm::MakeTaskResultMessage(tool_use_id_, false, text));
    }

private:
    tools::BackgroundTaskEvent Event(tools::BackgroundTaskEvent::State state) const {
        tools::BackgroundTaskEvent event;
        event.task_id = task_id_;
        event.tool_use_id = tool_use_id_;
        event.command = "make test";
        event.state = state;
        return event;
    }
    tools::ToolSpec spec_;
    std::string task_id_;
    std::mutex mu_;
    std::function<void(const tools::BackgroundTaskEvent&)> emit_;
    std::function<bool(llm::Message)> stage_;
    std::string tool_use_id_;
};

// The index of the first message whose text starts with `prefix` and holds
// `needle`; npos when none does.
std::size_t FindMessage(const llm::ChatRequest& request, std::string_view prefix,
                        std::string_view needle = {}) {
    for (std::size_t i = 0; i < request.messages.size(); ++i) {
        const std::string text = llm::TextOf(request.messages[i]);
        if (text.starts_with(prefix) && text.find(needle) != std::string::npos) return i;
    }
    return std::string::npos;
}

// A wait that should have ended but did not would hold the turn forever:
// past this many polls the job is finished anyway, so the test fails on its
// checks instead of hanging.
constexpr int kRunawayPolls = 50;

std::vector<std::string> OfferedTools(const llm::ChatRequest& request) {
    std::vector<std::string> names;
    for (const auto& tool : request.tools) names.push_back(tool.name);
    return names;
}

agent::LoopConfig BoundedTo(int max_turns) {
    agent::LoopConfig config;
    config.max_turns = max_turns;
    return config;
}

}  // namespace

namespace {

// Runs `body` as its call: what a test needs to happen between two rounds.
class CallbackTool : public FakeTool {
public:
    CallbackTool(std::string name, std::function<void()> body)
        : FakeTool(std::move(name)), body_(std::move(body)) {}
    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        body_();
        return FakeTool::execute(input, ctx);
    }

private:
    std::function<void()> body_;
};

}  // namespace

TEST_CASE("a task whose result arrived rounds ago does not hold the last round",
          "[agent_loop][background][max_turns]") {
    // The started-task log spans the turn: a task that ended and delivered
    // early is in it too, and must not hold the last round at all.
    Harness h;
    h.channels = agent::MakeSessionChannels();
    auto owned = std::make_unique<BackgroundJobTool>("bash", "bg-1");
    auto* job = owned.get();
    h.registry.Register(std::move(owned));
    h.registry.Register(
        std::make_unique<CallbackTool>("settle", [&] { job->Finish("the early result"); }));
    h.provider.PushResponse(ToolUseResponse("tu1", "bash"));
    h.provider.PushResponse(ToolUseResponse("tu2", "settle"));
    h.provider.PushResponse(TextResponse("done"));
    int last_round_polls = 0;
    h.before_running_poll = [&] {
        if (h.provider.call_count() == 2) ++last_round_polls;
    };
    h.Build({}, BoundedTo(3));

    h.loop->RunTurn(UserText("go"));

    REQUIRE(h.provider.call_count() == 3);
    CHECK(last_round_polls == 1);
    CHECK(FindMessage(h.provider.requests()[2], common::kTaskResultTag, "the early result") !=
          std::string::npos);
}

TEST_CASE("a bounded turn's last round waits for the background work the turn started",
          "[agent_loop][background][max_turns]") {
    // The limit lands while a build runs in the background. The loop waits
    // for it -- nothing is stopped -- and the last round answers from its
    // result, appended the usual way.
    for (const std::string tool : {"bash", "spawn_subagent"}) {
        INFO(tool);
        Harness h;
        h.channels = agent::MakeSessionChannels();
        auto owned = std::make_unique<BackgroundJobTool>(tool, "task-1");
        auto* job = owned.get();
        h.registry.Register(std::move(owned));
        h.provider.PushResponse(ToolUseResponse("tu1", tool));
        h.provider.PushResponse(TextResponse("the build passed"));
        // The job finishes only once the loop has seen it running at the
        // limit: no request goes out in between, so the last round can only
        // have its result if the loop waited for it.
        bool finished = false;
        int polls = 0;
        h.on_running_poll = [&](const std::vector<tools::RunningBackgroundTask>& running) {
            if (running.empty() || finished) return;
            if (h.provider.call_count() == 1 || ++polls > kRunawayPolls) {
                finished = true;
                job->Finish("all 12 tests passed");
            }
        };
        h.Build({}, BoundedTo(2));

        const auto result = h.loop->RunTurn(UserText("build and test"));

        CHECK(finished);
        CHECK(polls == 0);
        REQUIRE(h.provider.call_count() == 2);
        const auto& first = h.provider.requests()[0];
        const auto& last = h.provider.requests()[1];
        // Appended after the round's results and before the last round's
        // notice: the request before it is a prefix of this one, and the
        // tools array is the same -- the cached prefix holds.
        REQUIRE(last.messages.size() == first.messages.size() + 4);
        CHECK(FindMessage(last, common::kTaskResultTag, "all 12 tests passed") ==
              first.messages.size() + 2);
        CHECK(FindMessage(last, common::kFinalRoundTag) == first.messages.size() + 3);
        CHECK(OfferedTools(last) == OfferedTools(first));
        CHECK(last.tool_choice.kind == first.tool_choice.kind);
        CHECK(result.final_text == "the build passed");
        CHECK(result.hit_max_turns);
        CHECK(h.channels->RunningTasks().empty());
    }
}

TEST_CASE("a result staged just before the wait still precedes the last round",
          "[agent_loop][background][max_turns]") {
    // The task ends after the round's boundary flush and before the wait
    // first looks: nothing is left to wait for, but its result is staged,
    // and the last round must have it.
    Harness h;
    h.channels = agent::MakeSessionChannels();
    auto owned = std::make_unique<BackgroundJobTool>("bash", "bg-1");
    auto* job = owned.get();
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "bash"));
    h.provider.PushResponse(TextResponse("done"));
    bool finished = false;
    h.before_running_poll = [&] {
        if (h.provider.call_count() == 1 && !finished) {
            finished = true;
            job->Finish("quick result");
        }
    };
    h.Build({}, BoundedTo(2));

    h.loop->RunTurn(UserText("go"));

    CHECK(finished);
    REQUIRE(h.provider.call_count() == 2);
    const auto& first = h.provider.requests()[0];
    const auto& last = h.provider.requests()[1];
    CHECK(FindMessage(last, common::kTaskResultTag, "quick result") ==
          first.messages.size() + 2);
    CHECK(FindMessage(last, common::kFinalRoundTag) == first.messages.size() + 3);
}

TEST_CASE("a result staged while its task still runs waits for the task's end",
          "[agent_loop][background][max_turns]") {
    // A producer stages the result, then reports the end: a wait that looks
    // between the two still sees the task running and holds the last round
    // for it, and the flush after the wait carries the result.
    Harness h;
    h.channels = agent::MakeSessionChannels();
    auto owned = std::make_unique<BackgroundJobTool>("bash", "bg-1");
    auto* job = owned.get();
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "bash"));
    h.provider.PushResponse(TextResponse("done"));
    int polls = 0;
    h.before_running_poll = [&] {
        if (h.provider.call_count() != 1) return;
        ++polls;
        if (polls == 1) job->Stage("the late result");
        if (polls == 2) job->End();
    };
    h.Build({}, BoundedTo(2));

    h.loop->RunTurn(UserText("go"));

    CHECK(polls == 2);
    REQUIRE(h.provider.call_count() == 2);
    const auto& first = h.provider.requests()[0];
    const auto& last = h.provider.requests()[1];
    CHECK(FindMessage(last, common::kTaskResultTag, "the late result") ==
          first.messages.size() + 2);
    CHECK(FindMessage(last, common::kFinalRoundTag) == first.messages.size() + 3);
}

TEST_CASE("a node's last round submits after the turn's background work is waited for",
          "[agent_loop][background][max_turns][tool_choice]") {
    // tool_choice final: the last round keeps its tools and runs only the
    // call that ends the turn. The submit there follows the work's result.
    Harness h;
    h.channels = agent::MakeSessionChannels();
    auto owned = std::make_unique<BackgroundJobTool>("bash", "bg-1");
    auto* job = owned.get();
    h.registry.Register(std::move(owned));
    auto probe_owned = std::make_unique<RoundProbe>();
    auto* probe = probe_owned.get();
    h.registry.Register(std::move(probe_owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "bash"));
    h.provider.PushResponse(ToolUseResponse("tu2", "submit"));
    bool finished = false;
    int polls = 0;
    h.on_running_poll = [&](const std::vector<tools::RunningBackgroundTask>& running) {
        if (running.empty() || finished) return;
        if (h.provider.call_count() == 1 || ++polls > kRunawayPolls) {
            finished = true;
            job->Finish("build ok");
        }
    };
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Final;
    h.Build(preset, BoundedTo(2));

    const auto result = h.loop->RunTurn(UserText("build"));

    CHECK(polls == 0);
    REQUIRE(h.provider.call_count() == 2);
    const auto& first = h.provider.requests()[0];
    const auto& last = h.provider.requests()[1];
    CHECK(FindMessage(last, common::kTaskResultTag, "build ok") == first.messages.size() + 2);
    CHECK(FindMessage(last, common::kFinalRoundTag) == first.messages.size() + 3);
    // The last round's request is a normal round's: the whole tools array,
    // the same tool_choice.
    CHECK(OfferedTools(last) == OfferedTools(first));
    CHECK(last.tool_choice.kind == first.tool_choice.kind);
    REQUIRE(result.turn_result.has_value());
    REQUIRE(probe->final_round.size() == 1);
    CHECK(probe->final_round.front());
    CHECK(result.hit_max_turns);
}

TEST_CASE("a cancel or a pause ends the wait for the turn's background work",
          "[agent_loop][background][max_turns][cancel]") {
    for (const bool pause : {false, true}) {
        INFO((pause ? "pause" : "cancel"));
        Harness h;
        h.channels = agent::MakeSessionChannels();
        auto owned = std::make_unique<BackgroundJobTool>("bash", "bg-1");
        auto* job = owned.get();
        h.registry.Register(std::move(owned));
        h.provider.PushResponse(ToolUseResponse("tu1", "bash"));
        h.provider.PushResponse(TextResponse("not reached"));
        // Raised from inside the wait's own poll: the job never finishes
        // unless the wait outlived the cancel.
        bool runaway = false;
        int polls = 0;
        h.on_running_poll = [&](const std::vector<tools::RunningBackgroundTask>& running) {
            if (running.empty() || runaway) return;
            (pause ? h.pause_flag : h.cancel_flag).store(true);
            if (++polls > kRunawayPolls) {
                runaway = true;
                job->Finish("late");
            }
        };
        h.Build({}, BoundedTo(2));

        const auto result = h.loop->RunTurn(UserText("build"));

        CHECK_FALSE(runaway);
        CHECK(h.provider.call_count() == 1);
        CHECK(result.stop_reason ==
              (pause ? llm::StopReason::Paused : llm::StopReason::Cancelled));
        CHECK_FALSE(result.hit_max_turns);
        // Nothing was stopped: the work still runs, and its result arrives
        // at a later boundary.
        CHECK(h.channels->RunningTasks().size() == 1);
        job->Finish("done later");
    }
}

TEST_CASE("the wait before the last round leaves an earlier turn's work alone",
          "[agent_loop][background][max_turns]") {
    // A server an earlier turn started is not this turn's work: the last
    // round does not wait for it.
    Harness h;
    h.channels = agent::MakeSessionChannels();
    auto owned = std::make_unique<BackgroundJobTool>("bash", "bg-server");
    auto* server = owned.get();
    h.registry.Register(std::move(owned));
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "bash"));
    h.provider.PushResponse(TextResponse("server started"));
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("checked"));
    bool runaway = false;
    int polls = 0;
    h.on_running_poll = [&](const std::vector<tools::RunningBackgroundTask>& running) {
        if (running.empty() || runaway) return;
        if (++polls > kRunawayPolls) {
            runaway = true;
            server->Finish("stopped");
        }
    };
    h.Build({}, BoundedTo(0));
    h.loop->RunTurn(UserText("start the server"));
    REQUIRE(h.channels->RunningTasks().size() == 1);

    // The next turn is bounded; its last round does not wait for the server.
    h.loop->SetMaxTurns(2);
    const auto result = h.loop->RunTurn(UserText("check it"));

    CHECK_FALSE(runaway);
    CHECK(h.provider.call_count() == 4);
    CHECK(result.final_text == "checked");
    CHECK(h.channels->RunningTasks().size() == 1);
    server->Finish("stopped");
}

TEST_CASE("a bash command auto-detached mid-turn is waited for before the last round",
          "[agent_loop][background][max_turns][tools_bash]") {
    // The real producer: the command outlives the operator's foreground wait,
    // moves to the background, and finishes only once the loop waits at the
    // limit (it blocks on a file the wait's first poll creates).
    tools_bash::BashSettings settings;
    tools_bash::BashSessionStateStore states;
    tools_bash::BackgroundTaskRegistry background;
    Harness h;
    h.channels = agent::MakeSessionChannels();
    h.registry.Register(tools_bash::MakeBashTool(settings, states, background));
    const auto go = h.project.path() / "go";
    const std::string command = "echo building; while [ ! -e '" + go.string() +
                                "' ]; do sleep 0.02; done; echo build-ok";
    h.provider.PushResponse(ToolUseResponse("tu1", "bash", {{"command", command}}));
    h.provider.PushResponse(TextResponse("built"));
    h.on_running_poll = [&](const std::vector<tools::RunningBackgroundTask>& running) {
        if (!running.empty() && h.provider.call_count() == 1 && !std::filesystem::exists(go)) {
            std::ofstream(go) << "go";
        }
    };
    agent::LoopConfig config;
    config.max_turns = 2;
    config.tool_auto_detach = std::chrono::milliseconds(200);
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("build"));
    // A loop that never waited never created it: the command ends either way.
    const bool waited = std::filesystem::exists(go);
    if (!waited) std::ofstream(go) << "go";

    CHECK(waited);
    REQUIRE(h.provider.call_count() == 2);
    const auto& first = h.provider.requests()[0];
    const auto& last = h.provider.requests()[1];
    // Its own result said it moved to the background...
    REQUIRE(last.messages.size() == first.messages.size() + 4);
    std::string ack;
    for (const auto& block : last.messages[first.messages.size() + 1].content) {
        if (const auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
            for (const auto& part : result->content) ack += std::get<llm::TextBlock>(part).text;
        }
    }
    INFO(ack);
    CHECK(ack.find("continues in the background") != std::string::npos);
    CHECK(ack.find("build-ok") == std::string::npos);
    // ...and the rest arrived before the last round.
    CHECK(FindMessage(last, common::kTaskResultTag, "build-ok") == first.messages.size() + 2);
    CHECK(FindMessage(last, common::kFinalRoundTag) == first.messages.size() + 3);
    CHECK(result.final_text == "built");
    CHECK(testing::WaitForDeadline(std::chrono::seconds(10),
                                   [&] { return background.CountRunning("s1") == 0; }));
}

TEST_CASE("max_tool_result_bytes == 0 disables the ceiling", "[agent_loop][invariant]") {
    Harness h;
    auto owned =
        std::make_unique<FakeTool>("big", std::string(5000, 'x'));
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "big"));
    h.provider.PushResponse(TextResponse("done"));

    agent::LoopConfig config;
    config.max_tool_result_bytes = 0;
    h.Build({}, config);

    h.loop->RunTurn(UserText("go"));

    const llm::ToolResultBlock* result = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) result = r;
        }
    }
    REQUIRE(result != nullptr);
    REQUIRE(result->content.size() == 1);
    CHECK(std::get<llm::TextBlock>(result->content.front()).text.size() == 5000);
}

TEST_CASE("retryable errors retry, non-retryable propagate", "[agent_loop][retry]") {
    SECTION("retryable then success") {
        Harness h;
        h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RateLimit, "429"));
        h.provider.PushResponse(TextResponse("recovered"));
        h.Build({}, agent::LoopConfig{.max_retries = 3, .retry_base_delay = 0ms});

        const auto result = h.loop->RunTurn(UserText("hi"));
        CHECK(result.final_text == "recovered");
        CHECK(h.provider.call_count() == 2);
    }

    SECTION("non-retryable aborts immediately") {
        Harness h;
        h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::AuthError, "401"));
        h.provider.PushResponse(TextResponse("never reached"));
        h.Build({}, agent::LoopConfig{.max_retries = 3, .retry_base_delay = 0ms});

        CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
        CHECK(h.provider.call_count() == 1);
    }

    SECTION("retries are bounded") {
        Harness h;
        for (int i = 0; i < 5; ++i) {
            h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::ServerError, "500"));
        }
        h.Build({}, agent::LoopConfig{.max_retries = 2, .retry_base_delay = 0ms});

        CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
        CHECK(h.provider.call_count() == 3);  // initial + 2 retries
    }

    SECTION("a retry actually waits") {
        // The sections above set retry_base_delay to 0 so they measure attempt
        // counts without paying for them -- which means nothing there would
        // notice the backoff being deleted. ARCHITECTURE.md's loop pseudocode
        // and provider.hpp:82 both put backoff here precisely so a 429 is not
        // answered with four more requests inside a few milliseconds.
        Harness h;
        h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RateLimit, "429"));
        h.provider.PushResponse(TextResponse("recovered"));
        h.Build({}, agent::LoopConfig{.max_retries = 1, .retry_base_delay = 200ms});

        const auto started = std::chrono::steady_clock::now();
        const auto result = h.loop->RunTurn(UserText("hi"));
        const auto elapsed = std::chrono::steady_clock::now() - started;

        CHECK(result.final_text == "recovered");
        // Equal jitter draws from [ceiling/2, ceiling], so the floor is exact
        // and one run is enough to assert on. Full jitter would have made this
        // a coin flip -- a zero draw is legal there, so the test would pass with
        // the backoff deleted.
        CHECK(elapsed >= 100ms);
        CHECK(elapsed < 2s);
    }

    SECTION("cancelling during backoff does not wait it out") {
        // Otherwise CancelTurn is deaf for up to retry_max_delay -- the same
        // argument that put a cancel-polling sink in the compactor.
        Harness h;
        for (int i = 0; i < 4; ++i) {
            h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::ServerError, "500"));
        }
        h.Build({}, agent::LoopConfig{.max_retries = 3, .retry_base_delay = 30s});

        auto run = testing::RunInBackground([&h] {
            try {
                h.loop->RunTurn(UserText("hi"));
            } catch (const llm::LlmError&) {
            }
            return true;
        });
        std::this_thread::sleep_for(50ms);
        h.cancel_flag = true;
        REQUIRE(run.WaitFor(5s));  // not 30s
    }
}

TEST_CASE("retry backoff is bounded by retry_max_delay", "[agent_loop][retry]") {
    // The ceiling is what keeps a long-failing backend from pushing a turn's
    // last retry minutes out. Doubling is unbounded without it.
    Harness h;
    for (int i = 0; i < 12; ++i) {
        h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::ServerError, "500"));
    }
    h.Build({}, agent::LoopConfig{
                    .max_retries = 10, .retry_base_delay = 1ms, .retry_max_delay = 4ms});

    const auto started = std::chrono::steady_clock::now();
    CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    // Ten retries at an unbounded 1ms doubling would be ~1s of sleeps; capped at
    // 4ms each it is 20-40ms. The floor proves the sleeps happened at all, so
    // this cannot pass by the backoff having been removed.
    CHECK(elapsed >= 20ms);
    CHECK(elapsed < 1s);
    CHECK(h.provider.call_count() == 11);
}

TEST_CASE("each retry is announced before its wait, with why and how long",
          "[agent_loop][retry]") {
    // A turn stalled in backoff was silent: a headless run looked hung, and a
    // client that had streamed the failed attempt's text could not know the
    // next attempt would stream it again.
    Harness h;
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::ServerError, "overloaded", 529));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RateLimit, "slow down", 429,
                                       std::chrono::milliseconds(30)));
    h.provider.PushResponse(TextResponse("recovered"));
    h.Build({}, agent::LoopConfig{.max_retries = 4, .retry_base_delay = 0ms});

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(result.final_text == "recovered");
    REQUIRE(h.retries.size() == 2);
    CHECK(h.retries[0].attempt == 1);
    CHECK(h.retries[0].max_retries == 4);
    CHECK(h.retries[0].category == llm::LlmErrorCategory::ServerError);
    CHECK(h.retries[0].message == "overloaded");
    CHECK(h.retries[0].http_status == 529);
    CHECK(h.retries[0].delay == 0ms);
    CHECK(h.retries[1].attempt == 2);
    CHECK(h.retries[1].category == llm::LlmErrorCategory::RateLimit);
    CHECK(h.retries[1].delay == 30ms);  // the Retry-After, announced as waited
}

TEST_CASE("no retry is announced for an error that is not retried", "[agent_loop][retry]") {
    Harness h;
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::ServerError, "500"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::ServerError, "500"));
    h.Build({}, agent::LoopConfig{.max_retries = 1, .retry_base_delay = 0ms});

    CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
    CHECK(h.retries.size() == 1);  // the last failure ends the turn instead
}

TEST_CASE("backoff saturates at its ceiling instead of overflowing", "[agent_loop][retry]") {
    // Both delays are settings now (provider_retry), so base << attempt is no
    // longer bounded by a small constant.
    agent::RetryPolicy policy(std::chrono::hours(24 * 365), std::chrono::hours(24 * 365 * 2),
                              [] { return false; });
    for (const int attempt : {0, 1, 2, 30, 62, 100}) {
        const auto delay = policy.BackoffDelay(attempt);
        CHECK(delay >= std::chrono::hours(24 * 365) / 2);
        CHECK(delay <= std::chrono::hours(24 * 365 * 2));
    }
    agent::RetryPolicy doubling(100ms, 1000ms, [] { return false; });
    CHECK(doubling.BackoffDelay(0) <= 100ms);
    CHECK(doubling.BackoffDelay(3) >= 400ms);  // 800ms ceiling, half fixed
    CHECK(doubling.BackoffDelay(3) <= 800ms);
    CHECK(doubling.BackoffDelay(40) >= 500ms);  // capped at 1000ms
    CHECK(doubling.BackoffDelay(40) <= 1000ms);
}

TEST_CASE("max_tokens is surfaced, not collapsed into end_turn", "[agent_loop][invariant]") {
    // Otherwise output is truncated mid-sentence and the turn looks successful.
    Harness h;
    h.provider.PushResponse(TextResponse("truncated mid-", llm::StopReason::MaxTokens));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("write an essay"));

    CHECK(result.stop_reason == llm::StopReason::MaxTokens);
    CHECK(result.stop_reason != llm::StopReason::EndTurn);
    CHECK(h.provider.call_count() == 1);  // does not loop on a truncated turn
}

namespace {

// A response streamed as `cycles` repeats of one looping block, in small
// deltas the way a provider sends them.
std::vector<llm::StreamEvent> LoopingStream(int cycles) {
    const std::string block = "Let me issue the call.\n\nLet me run.\n\nLet me do it.\n\n";
    std::vector<llm::StreamEvent> events{llm::StreamEvent{llm::MessageStartEvent{"m-1", "m"}}};
    for (int i = 0; i < cycles; ++i) {
        for (std::size_t at = 0; at < block.size(); at += 8) {
            events.emplace_back(llm::TextDeltaEvent{0, block.substr(at, 8)});
        }
    }
    return events;
}

std::size_t TextDeltasSeen(const std::vector<llm::StreamEvent>& events) {
    return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [](const auto& e) {
        return std::holds_alternative<llm::TextDeltaEvent>(e);
    }));
}

}  // namespace

// Stops once it has seen `after` text deltas; trims the cut block to "kept".
class CountingGuard final : public agent::StreamGuardFactory {
public:
    explicit CountingGuard(int after, bool throws = false) : after_(after), throws_(throws) {}
    std::unique_ptr<agent::StreamGuard> Begin(const agent::StreamGuardRequest&) override {
        ++begun;
        struct Guard final : agent::StreamGuard {
            int left;
            bool throws;
            std::optional<agent::StreamStop> OnDelta(agent::StreamChannel channel,
                                                     std::string_view) override {
                if (throws) throw std::runtime_error("broken guard");
                if (channel != agent::StreamChannel::kText || --left > 0) return std::nullopt;
                return agent::StreamStop{"looping", [](std::string& text) { text = "kept"; },
                                         /*code=*/""};
            }
        };
        auto guard = std::make_unique<Guard>();
        guard->left = after_;
        guard->throws = throws_;
        return guard;
    }
    int begun = 0;

private:
    int after_;
    bool throws_;
};

TEST_CASE("a stream guard's stop cuts the response off and ends the turn Guarded",
          "[agent_loop][stream_guard]") {
    Harness h;
    const auto stream = LoopingStream(50);
    llm::ChatResponse partial = TextResponse("thinking it over");
    partial.content.front() = llm::ThinkingBlock{"thinking it over", "m", std::string("sig")};
    partial.content.push_back(llm::TextBlock{"the loop so far"});
    h.provider.PushPartialOnAbort(std::move(partial), stream);
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    guards.SetAttribution("looper");
    auto factory = std::make_shared<CountingGuard>(10);
    guards.Register(factory);
    guards.ClearAttribution();
    agent::LoopConfig config;
    config.stream_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("do it"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    CHECK(result.guard_stop ==
          std::optional<std::string>("'looper': looping"));
    CHECK(h.provider.call_count() == 1);   // not retried: it would go wrong again
    CHECK(factory->begun == 1);
    // The tripping delta and everything after it never reached the client.
    CHECK(TextDeltasSeen(h.seen_events) == 9);
    // Stored with the guard's trim on the text block only; the thinking
    // block it did not touch keeps its producer and provider record.
    const auto& stored = h.store.messages.back();
    REQUIRE(stored.content.size() == 2);
    const auto& thinking = std::get<llm::ThinkingBlock>(stored.content[0]);
    CHECK(thinking.producer == "m");
    CHECK(thinking.provider_data == std::optional<std::string>("sig"));
    CHECK(std::get<llm::TextBlock>(stored.content[1]).text == "kept");
}

TEST_CASE("a throwing stream guard fails open", "[agent_loop][stream_guard]") {
    Harness h;
    const auto stream = LoopingStream(5);
    h.provider.PushResponse(TextResponse("the whole loop"), stream);
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    guards.Register(std::make_shared<CountingGuard>(1, /*throws=*/true));
    agent::LoopConfig config;
    config.stream_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("do it"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(TextDeltasSeen(h.seen_events) == TextDeltasSeen(stream));
}

// Records what it was asked; refuses from round `refuse_at` on (0 = never).
class RecordingGate final : public agent::RoundGate {
public:
    explicit RecordingGate(int refuse_at, bool throws = false)
        : refuse_at_(refuse_at), throws_(throws) {}
    std::optional<agent::RoundRefusal> Check(const agent::RoundGateRequest& request) override {
        rounds.push_back(request.round);
        rounds_seen.push_back(request.turn_rounds);
        roots.push_back(request.root_session_id);
        sessions.push_back(request.session_id);
        models.push_back(request.model);
        providers.push_back(request.provider.name);
        options.push_back(request.options);
        estimates.push_back(request.estimated_input_tokens);
        caps.push_back(request.max_output_tokens);
        if (throws_) throw std::runtime_error("ledger unreadable");
        if (refuse_at_ > 0 && request.round >= refuse_at_) {
            return agent::RoundRefusal{"budget reached", "budget"};
        }
        return std::nullopt;
    }
    std::vector<int> rounds;
    std::vector<std::vector<agent::RoundUsage>> rounds_seen;
    std::vector<std::string> roots;
    std::vector<std::string> sessions;
    std::vector<std::string> models;
    std::vector<std::string> providers;
    std::vector<nlohmann::json> options;
    std::vector<std::optional<std::int64_t>> estimates;
    std::vector<std::optional<int>> caps;

private:
    int refuse_at_;
    bool throws_;
};

TEST_CASE("a round gate is asked before every request and sees the turn so far",
          "[agent_loop][round_gate]") {
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    h.provider.PushResponse(TextResponse("done"));
    agent::RoundGateRegistry gates(minimal::common::DefaultLogger());
    gates.SetAttribution("budget");
    auto gate = std::make_shared<RecordingGate>(0);
    gates.Register(gate);
    gates.ClearAttribution();
    h.root_session_id = "root-1";
    h.run_options = {{"budget", {{"max_usd", 5}}}, {"other", {{"x", 1}}}};
    agent::LoopConfig config;
    config.round_gates = &gates;
    agent::AgentPreset preset;
    preset.model_ref = common::ModelRef{"local", "test-model"};
    h.Build(std::move(preset), config);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(gate->rounds == std::vector<int>{1, 2});
    // Which provider the request goes to, for a gate pricing it.
    CHECK(gate->providers == std::vector<std::string>{"local", "local"});
    CHECK(gate->rounds_seen[0].empty());
    // Round 2 sees round 1 as the response reported it.
    REQUIRE(gate->rounds_seen[1].size() == 1);
    const auto& first = gate->rounds_seen[1][0];
    CHECK(first.model == "test-model");
    CHECK(first.usage.input_tokens == 10);
    CHECK(first.usage.output_tokens == 5);
    CHECK_FALSE(first.usage_estimated);
    CHECK(gate->roots == std::vector<std::string>{"root-1", "root-1"});
    CHECK(gate->sessions == std::vector<std::string>{"s1", "s1"});
    CHECK(gate->models == std::vector<std::string>{"test-model", "test-model"});
    // Its own plugin's options only.
    CHECK(gate->options[0] == nlohmann::json{{"max_usd", 5}});
    // The request as the builder sizes it. Round 1 has nothing reported:
    // counted whole. Round 2 is round 1's report (10) plus a count of what
    // round 1 added -- its assistant message and the tool result.
    REQUIRE(gate->estimates[0].has_value());
    REQUIRE(gate->estimates[1].has_value());
    CHECK(*gate->estimates[0] > 0);
    const auto& history = h.loop->history();
    REQUIRE(history.size() >= 3);
    const auto tokens = [](const llm::Message& message) {
        return (tokens_estimate::EstimateBytes(std::nullopt, {}, std::span(&message, 1)) + 3) / 4;
    };
    CHECK(*gate->estimates[1] == 10 + tokens(history[1]) + tokens(history[2]));

    // A new turn starts its rounds afresh.
    h.provider.PushResponse(TextResponse("again"));
    (void)h.loop->RunTurn(UserText("again"));
    REQUIRE(gate->rounds.size() == 3);
    CHECK(gate->rounds[2] == 1);
    CHECK(gate->rounds_seen[2].empty());
}

TEST_CASE("a round gate's refusal sends nothing and ends the turn Guarded on a paired boundary",
          "[agent_loop][round_gate]") {
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    h.provider.PushResponse(TextResponse("never requested"));
    agent::RoundGateRegistry gates(minimal::common::DefaultLogger());
    gates.SetAttribution("budget");
    auto gate = std::make_shared<RecordingGate>(2);
    gates.Register(gate);
    gates.ClearAttribution();
    agent::LoopConfig config;
    config.round_gates = &gates;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    CHECK(result.guard_stop == std::optional<std::string>("'budget': budget reached"));
    // The machine-readable half: the plugin and its code.
    CHECK(result.guard_plugin == "budget");
    CHECK(result.guard_code == "budget");
    CHECK(h.provider.call_count() == 1);
    // The tool round committed whole: user prompt, the call, its result --
    // and nothing after it.
    REQUIRE(h.store.messages.size() == 3);
    const auto& call = h.store.messages[1];
    const auto& last = h.store.messages[2];
    REQUIRE(std::holds_alternative<llm::ToolUseBlock>(call.content.front()));
    REQUIRE(std::holds_alternative<llm::ToolResultBlock>(last.content.front()));
    CHECK(std::get<llm::ToolResultBlock>(last.content.front()).tool_use_id ==
          std::get<llm::ToolUseBlock>(call.content.front()).id);
    // No root named: the session is its own.
    REQUIRE_FALSE(gate->roots.empty());
    CHECK(gate->roots.front() == "s1");
}

TEST_CASE("a throwing round gate fails closed", "[agent_loop][round_gate]") {
    Harness h;
    h.provider.PushResponse(TextResponse("never requested"));
    agent::RoundGateRegistry gates(minimal::common::DefaultLogger());
    gates.SetAttribution("budget");
    gates.Register(std::make_shared<RecordingGate>(0, /*throws=*/true));
    gates.ClearAttribution();
    agent::LoopConfig config;
    config.round_gates = &gates;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    REQUIRE(result.guard_stop.has_value());
    CHECK(result.guard_stop->find("'budget': the gate failed: ledger unreadable") == 0);
    CHECK(h.provider.call_count() == 0);
}

// Trips on the Nth round of a turn, or throws on the Mth; records what each
// round showed it.
class CountingRoundGuard final : public agent::RoundGuardFactory {
public:
    struct Seen {
        std::string id;
        std::string name;
        nlohmann::json input;
        bool is_error;
        std::string result;
    };

    explicit CountingRoundGuard(int after, int throw_on = 0,
                                std::string reason = "same call again")
        : after_(after), throw_on_(throw_on), reason_(std::move(reason)) {}

    std::unique_ptr<agent::RoundGuard> Begin(const agent::RoundGuardTurn&) override {
        ++begun;
        struct Guard final : agent::RoundGuard {
            CountingRoundGuard* owner;
            int left;
            int round = 0;
            std::optional<agent::RoundStop> OnRound(
                std::span<const agent::RoundCall> calls) override {
                if (++round == owner->throw_on_) throw std::runtime_error("broken guard");
                for (const auto& call : calls) {
                    owner->seen.push_back({std::string(call.id), std::string(call.name),
                                           call.input, call.is_error, std::string(call.result)});
                }
                if (--left > 0) return std::nullopt;
                return agent::RoundStop{owner->reason_, /*code=*/""};
            }
        };
        auto guard = std::make_unique<Guard>();
        guard->owner = this;
        guard->left = after_;
        return guard;
    }
    int begun = 0;
    std::vector<Seen> seen;

private:
    int after_;
    int throw_on_;
    std::string reason_;
};

TEST_CASE("a round guard's stop ends the turn Guarded after the round commits",
          "[agent_loop][round_guard]") {
    Harness h;
    auto& tool = h.AddTool("read");
    tool.set_is_error(true);
    for (int i = 0; i < 5; ++i) {
        h.provider.PushResponse(
            ToolUseResponse("tu" + std::to_string(i), "read", {{"path", "a.txt"}}));
    }
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    guards.SetAttribution("looper");
    auto factory = std::make_shared<CountingRoundGuard>(3);
    guards.Register(factory);
    guards.ClearAttribution();
    agent::LoopConfig config;
    config.round_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("read it"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    CHECK(result.guard_stop ==
          std::optional<std::string>("'looper': same call again"));
    // Three rounds ran and no provider call followed the third.
    CHECK(h.provider.call_count() == 3);
    CHECK(tool.calls.size() == 3);
    CHECK(factory->begun == 1);   // one guard for the whole turn
    // The guard saw each call with the result the model reads.
    REQUIRE(factory->seen.size() == 3);
    CHECK(factory->seen[0].id == "tu0");
    CHECK(factory->seen[0].name == "read");
    CHECK(factory->seen[0].input == nlohmann::json{{"path", "a.txt"}});
    CHECK(factory->seen[0].is_error);
    CHECK(factory->seen[0].result == "ok");
    // The tripping round is answered and persisted: the transcript ends on
    // its results, not on an orphaned call.
    REQUIRE(h.store.messages.size() == 7);
    CHECK(std::holds_alternative<llm::ToolResultBlock>(h.store.messages.back().content.front()));
}

TEST_CASE("a round guard's stop on the last round reports the guard, not the ceiling",
          "[agent_loop][round_guard]") {
    // The ceiling flag is set once the last round's response arrives; a
    // guard that then stops the turn is why it ended.
    Harness h;
    h.AddTool("read");
    for (int i = 0; i < 3; ++i) {
        h.provider.PushResponse(ToolUseResponse("tu" + std::to_string(i), "read"));
    }
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    guards.SetAttribution("looper");
    guards.Register(std::make_shared<CountingRoundGuard>(2));
    guards.ClearAttribution();
    agent::LoopConfig config;
    config.max_turns = 2;
    config.round_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("read it"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    CHECK_FALSE(result.hit_max_turns);
    CHECK(h.provider.call_count() == 2);   // no yank follows the stop
}

TEST_CASE("a throwing round guard is dropped for the rest of the turn",
          "[agent_loop][round_guard]") {
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(ToolUseResponse("tu2", "read"));
    h.provider.PushResponse(TextResponse("done"));
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    // Throws on the first round; would stop on the second if it were still asked.
    auto factory = std::make_shared<CountingRoundGuard>(2, /*throw_on=*/1);
    guards.Register(factory);
    agent::LoopConfig config;
    config.round_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("read it"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(h.provider.call_count() == 3);
    CHECK(factory->seen.empty());
}

TEST_CASE("round guards: a factory that throws sits the turn out; the first stop wins",
          "[agent_loop][round_guard]") {
    struct ThrowingFactory final : agent::RoundGuardFactory {
        std::unique_ptr<agent::RoundGuard> Begin(const agent::RoundGuardTurn&) override {
            throw std::runtime_error("cannot start");
        }
    };
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("unreached"));
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    guards.SetAttribution("broken");
    guards.Register(std::make_shared<ThrowingFactory>());
    guards.SetAttribution("first");
    guards.Register(std::make_shared<CountingRoundGuard>(1, 0, "first reason"));
    guards.SetAttribution("second");
    auto second = std::make_shared<CountingRoundGuard>(1, 0, "second reason");
    guards.Register(second);
    guards.ClearAttribution();
    agent::LoopConfig config;
    config.round_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("read it"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    CHECK(result.guard_stop ==
          std::optional<std::string>("'first': first reason"));
    CHECK(second->seen.empty());   // not asked once the first stopped
}

TEST_CASE("round guards see every call of a parallel round with its own result",
          "[agent_loop][round_guard]") {
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("read", "read out"));
    auto failing = std::make_unique<FakeTool>("write", "write failed");
    failing->set_is_error(true);
    h.registry.Register(std::move(failing));
    h.provider.PushResponse(MultiToolUseResponse({{"tu1", "read"}, {"tu2", "write"}}));
    h.provider.PushResponse(TextResponse("done"));
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    auto factory = std::make_shared<CountingRoundGuard>(5);
    guards.Register(factory);
    agent::LoopConfig config;
    config.round_guards = &guards;
    h.Build({}, config);

    h.loop->RunTurn(UserText("both"));

    REQUIRE(factory->seen.size() == 2);
    CHECK(factory->seen[0].id == "tu1");
    CHECK(factory->seen[0].result == "read out");
    CHECK_FALSE(factory->seen[0].is_error);
    CHECK(factory->seen[1].id == "tu2");
    CHECK(factory->seen[1].result == "write failed");
    CHECK(factory->seen[1].is_error);
}

TEST_CASE("a round that ends the turn anyway is not shown to round guards",
          "[agent_loop][round_guard]") {
    Harness h;
    auto& tool = h.AddTool("submit");
    tool.set_turn_result({{"answer", 42}});
    h.provider.PushResponse(ToolUseResponse("tu1", "submit"));
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    auto factory = std::make_shared<CountingRoundGuard>(1);
    guards.Register(factory);
    agent::LoopConfig config;
    config.round_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("answer"));

    // Ends for its own reason, not Guarded.
    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.turn_result.has_value());
    CHECK(factory->seen.empty());
}

TEST_CASE("each turn gets a fresh round guard", "[agent_loop][round_guard]") {
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("first done"));
    h.provider.PushResponse(ToolUseResponse("tu2", "read"));
    h.provider.PushResponse(TextResponse("second done"));
    agent::RoundGuardRegistry guards(minimal::common::DefaultLogger());
    // Would trip on a second round, were rounds counted across turns.
    auto factory = std::make_shared<CountingRoundGuard>(2);
    guards.Register(factory);
    agent::LoopConfig config;
    config.round_guards = &guards;
    h.Build({}, config);

    CHECK(h.loop->RunTurn(UserText("one")).stop_reason == llm::StopReason::EndTurn);
    CHECK(h.loop->RunTurn(UserText("two")).stop_reason == llm::StopReason::EndTurn);
    CHECK(factory->begun == 2);
}

namespace {

// Stops on the first delta of `channel`, with `trim` as the stop's trim.
class ChannelGuard final : public agent::StreamGuardFactory {
public:
    ChannelGuard(agent::StreamChannel channel, std::function<void(std::string&)> trim)
        : channel_(channel), trim_(std::move(trim)) {}
    std::unique_ptr<agent::StreamGuard> Begin(const agent::StreamGuardRequest&) override {
        ++begun;
        struct Guard final : agent::StreamGuard {
            agent::StreamChannel channel;
            std::function<void(std::string&)> trim;
            std::optional<agent::StreamStop> OnDelta(agent::StreamChannel seen,
                                                     std::string_view) override {
                if (seen != channel) return std::nullopt;
                return agent::StreamStop{"stuck", trim, /*code=*/""};
            }
        };
        auto guard = std::make_unique<Guard>();
        guard->channel = channel_;
        guard->trim = trim_;
        return guard;
    }
    int begun = 0;

private:
    agent::StreamChannel channel_;
    std::function<void(std::string&)> trim_;
};

llm::ChatResponse ThinkingThenText(const std::string& thinking, const std::string& text) {
    llm::ChatResponse response = TextResponse(text);
    llm::ThinkingBlock block{thinking};
    block.producer = "m";  // as the provider stamps it
    block.provider_data = R"({"signature":"sig"})";  // a platform's record of it
    response.content.insert(response.content.begin(), std::move(block));
    return response;
}

}  // namespace

TEST_CASE("a stream guard's throwing trim keeps the block as streamed, still Guarded",
          "[agent_loop][stream_guard]") {
    // The trim is plugin code under the guard's fail-open contract: a throw
    // used to unwind the turn as Unknown, the streamed text stored untrimmed.
    Harness h;
    h.provider.PushPartialOnAbort(ThinkingThenText("pondering", "the loop so far"),
                                  LoopingStream(2));
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    guards.Register(std::make_shared<ChannelGuard>(
        agent::StreamChannel::kText, [](std::string&) { throw std::runtime_error("bad trim"); }));
    agent::LoopConfig config;
    config.stream_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("do it"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    const auto& stored = h.store.messages.back();
    REQUIRE(stored.content.size() == 2);
    CHECK(std::get<llm::TextBlock>(stored.content[1]).text == "the loop so far");
}

TEST_CASE("a thinking-channel stop trims the thinking block and drops its producer and provider_data",
          "[agent_loop][stream_guard]") {
    Harness h;
    std::vector<llm::StreamEvent> stream{llm::StreamEvent{llm::MessageStartEvent{"m-1", "m"}},
                                         llm::StreamEvent{llm::ThinkingDeltaEvent{0, "again "}}};
    h.provider.PushPartialOnAbort(ThinkingThenText("again again again", "text"), stream);
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    guards.Register(std::make_shared<ChannelGuard>(agent::StreamChannel::kThinking,
                                                   [](std::string& text) { text = "again"; }));
    agent::LoopConfig config;
    config.stream_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("do it"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    const auto& stored = h.store.messages.back();
    REQUIRE(stored.content.size() == 2);
    const auto& thinking = std::get<llm::ThinkingBlock>(stored.content[0]);
    CHECK(thinking.text == "again");
    CHECK(thinking.producer.empty());              // no longer what the model wrote: never replayed
    CHECK_FALSE(thinking.provider_data.has_value());  // the record covered the text as streamed
    CHECK(std::get<llm::TextBlock>(stored.content[1]).text == "text");   // other channel untouched

    SECTION("a trim that changes nothing keeps the producer and record") {
        Harness k;
        k.provider.PushPartialOnAbort(ThinkingThenText("fine", "text"), stream);
        agent::StreamGuardRegistry same(minimal::common::DefaultLogger());
        same.Register(std::make_shared<ChannelGuard>(agent::StreamChannel::kThinking,
                                                     [](std::string&) {}));
        agent::LoopConfig same_config;
        same_config.stream_guards = &same;
        k.Build({}, same_config);
        k.loop->RunTurn(UserText("do it"));
        const auto& kept = std::get<llm::ThinkingBlock>(k.store.messages.back().content[0]);
        CHECK(kept.producer == "m");
        CHECK(kept.provider_data == std::optional<std::string>(R"({"signature":"sig"})"));
    }
}

TEST_CASE("every retry gets a fresh guard set", "[agent_loop][stream_guard][retry]") {
    Harness h;
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RateLimit, "429"));
    h.provider.PushResponse(TextResponse("recovered"));
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    auto factory = std::make_shared<CountingGuard>(1000);
    guards.Register(factory);
    agent::LoopConfig config{.max_retries = 3, .retry_base_delay = 0ms};
    config.stream_guards = &guards;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(result.final_text == "recovered");
    CHECK(factory->begun == 2);
}

TEST_CASE("a guard stop on the last round reports the guard, not the round ceiling",
          "[agent_loop][stream_guard]") {
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    h.provider.PushPartialOnAbort(TextResponse("the loop so far"), LoopingStream(2));
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    guards.Register(std::make_shared<ChannelGuard>(agent::StreamChannel::kText, nullptr));
    agent::AgentPreset preset;
    preset.steps = 2;
    agent::LoopConfig config;
    config.stream_guards = &guards;
    h.Build(preset, config);

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.stop_reason == llm::StopReason::Guarded);
    CHECK_FALSE(result.hit_max_turns);
}

TEST_CASE("stream guards: the first registered stop wins; a broken one drops out",
          "[agent_loop][stream_guard]") {
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    const auto add = [&guards](const std::string& plugin,
                               std::shared_ptr<agent::StreamGuardFactory> factory) {
        guards.SetAttribution(plugin);
        guards.Register(std::move(factory));
        guards.ClearAttribution();
    };
    add("broken", std::make_shared<CountingGuard>(1, /*throws=*/true));
    add("first", std::make_shared<CountingGuard>(2));
    add("second", std::make_shared<CountingGuard>(2));
    // A factory that throws sits the request out.
    struct ThrowingFactory final : agent::StreamGuardFactory {
        std::unique_ptr<agent::StreamGuard> Begin(const agent::StreamGuardRequest&) override {
            throw std::runtime_error("no guard today");
        }
    };
    add("absent", std::make_shared<ThrowingFactory>());

    auto set = guards.Begin({"s-1", "m"});
    CHECK_FALSE(set.OnDelta(agent::StreamChannel::kText, "a"));   // "broken" throws: dropped
    const auto stop = set.OnDelta(agent::StreamChannel::kText, "b");
    REQUIRE(stop.has_value());
    CHECK(stop->plugin == "first");   // both tripped on this delta: load order decides
    CHECK(stop->stop.reason == "looping");
}

TEST_CASE("cancellation stops the loop and keeps what completed", "[agent_loop][cancel]") {
    Harness h;
    h.provider.PushResponse(TextResponse("first"));
    h.provider.PushResponse(TextResponse("should not run"));
    h.Build();

    h.loop->RunTurn(UserText("hi"));
    const std::size_t after_first = h.store.messages.size();

    h.cancel_flag = true;
    const auto result = h.loop->RunTurn(UserText("again"));

    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    // The seed message is still persisted; no further provider call happened.
    CHECK(h.store.messages.size() == after_first + 1);
    CHECK(h.provider.call_count() == 1);
}

TEST_CASE("tools reach the request sorted and stable", "[agent_loop][invariant]") {
    // tools sits at the front of the cached prefix and is rebuilt every turn, so
    // unstable ordering silently destroys prompt-cache hits with no symptom but
    // cost. Registration order here is deliberately reverse-alphabetical.
    Harness h;
    h.AddTool("zebra");
    h.AddTool("alpha");
    h.AddTool("middle");
    h.provider.PushResponse(TextResponse("ok"));
    h.Build();

    const auto first = h.loop->BuildChatRequest();
    const auto second = h.loop->BuildChatRequest();

    REQUIRE(first.tools.size() == 3);
    CHECK(first.tools[0].name == "alpha");
    CHECK(first.tools[1].name == "middle");
    CHECK(first.tools[2].name == "zebra");

    REQUIRE(second.tools.size() == first.tools.size());
    for (std::size_t i = 0; i < first.tools.size(); ++i) {
        CHECK(first.tools[i].name == second.tools[i].name);
    }
}

TEST_CASE("the cached system/tools follow registry changes and SetPreset",
          "[agent_loop][invariant]") {
    // The system prompt + tools array is cached across rounds; anything that
    // changes its inputs must be seen by the very next request.
    Harness h;
    h.AddTool("alpha");
    agent::AgentPreset both;
    both.tools = {"alpha", "beta"};
    h.Build(both);
    CHECK(h.loop->BuildChatRequest().tools.size() == 1);

    // A registry mutation after the first build -- the shape of a listed
    // tool's plugin registering it on another thread.
    h.AddTool("beta");
    CHECK(h.loop->BuildChatRequest().tools.size() == 2);

    agent::AgentPreset narrowed;
    narrowed.tools = {"alpha"};
    narrowed.provider.model_name = "test-model";
    narrowed.system_prompt = "narrowed";
    h.loop->SetPreset(std::move(narrowed));
    const auto request = h.loop->BuildChatRequest();
    REQUIRE(request.tools.size() == 1);
    CHECK(request.tools[0].name == "alpha");
    REQUIRE(request.system.has_value());
    CHECK(*request.system == "narrowed");
}

TEST_CASE("the cached per-message counts match a full walk through every rewrite",
          "[agent_loop][invariant][tokens]") {
    // The meter counts each message once and extends over appends; a rewrite
    // (a fold, a rewind) starts it over. Its figure must agree with a count
    // of the request from scratch after appends, a committed tool round, a
    // compaction fold and a rewind.
    // The backend reports nothing, so no report anchors the figure: it is
    // the count alone throughout.
    Harness h;
    h.AddTool("starter");
    const auto unreported = [](llm::ChatResponse response) {
        response.usage = llm::Usage{};
        return response;
    };
    h.provider.PushResponse(unreported(ToolUseResponse("tu1", "starter", {{"what", "build"}})));
    h.provider.PushResponse(unreported(TextResponse("done")));
    h.provider.PushResponse(unreported(TextResponse("again")));
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{}, compactor);
    const auto check_running = [&] {
        // The fixed part and each message on their own, as the meter counts.
        const auto request = h.loop->BuildChatRequest();
        // Each count rounded up, as the estimate counts.
        const auto tokens = [](std::int64_t bytes) { return (bytes + 3) / 4; };
        std::int64_t expected =
            tokens(tokens_estimate::EstimateBytes(request.system, request.tools, {}));
        for (const auto& message : h.loop->history()) {
            expected += tokens(tokens_estimate::EstimateBytes(std::nullopt, {}, std::span(&message, 1)));
        }
        CHECK(h.loop->ContextTokens() == expected);
    };

    check_running();  // empty
    h.loop->RunTurn(UserText("go"));  // seed append + a committed tool round + final text
    REQUIRE(h.loop->history().size() == 4);
    check_running();
    h.loop->RunTurn(UserText("more"));
    check_running();
    REQUIRE(h.loop->CompactNow().has_value());  // in-place [summary + tail] rebuild
    check_running();
    const auto before_rewind = h.loop->history().size();
    h.loop->TruncateAfter(5);  // rewind: drops "again" (seq 5)
    CHECK(h.loop->history().size() == before_rewind - 1);
    check_running();
}

TEST_CASE("TruncateAfter never erases from an unmapped or out-of-range index",
          "[agent_loop][rewind]") {
    // A summary head with no persisted portion passed the guard as base 0,
    // and the erase index was never clamped: erasing from past end() is UB.
    using Result = agent::WorkingHistory::TruncateResult;
    InMemoryHistoryStore store;
    agent::WorkingHistory summary_only(store, {UserText("[summary]"), UserText("a")},
                                       std::nullopt, /*head_is_summary=*/true);
    CHECK(summary_only.TruncateAfter(10) == Result::kUnmapped);
    CHECK(summary_only.messages().size() == 2);

    agent::WorkingHistory mapped(store, {UserText("a"), UserText("b")}, 5, false);
    CHECK(mapped.TruncateAfter(100) == Result::kNothingToTruncate);
    CHECK(mapped.TruncateAfter(7) == Result::kNothingToTruncate);  // one past the last row
    CHECK(mapped.messages().size() == 2);
    CHECK(mapped.TruncateAfter(6) == Result::kTruncated);  // drops b (seq 6)
    CHECK(mapped.messages().size() == 1);
}

TEST_CASE("Restore behind a summary head with no persisted portion keeps the head",
          "[agent_loop][rewind][regression]") {
    // Restore cleared head_is_summary, so the persisted portion's seq mapping
    // counted the synthetic summary as its first row: off by one.
    using Result = agent::WorkingHistory::TruncateResult;
    InMemoryHistoryStore store;
    agent::WorkingHistory history(store, {UserText("[summary]")}, std::nullopt,
                                  /*head_is_summary=*/true);
    REQUIRE(history.Restore({UserText("x"), UserText("y")}, 4));
    CHECK(history.head_is_summary());
    CHECK(history.first_persisted_seq() == std::optional<std::int64_t>(4));
    CHECK(history.TruncateAfter(5) == Result::kTruncated);  // drops y (seq 5) only
    CHECK(history.messages().size() == 2);
}

TEST_CASE("project context rides the session, not the preset", "[agent_loop][invariant]") {
    // AGENTS.md/CLAUDE.md is a SESSION property held by the loop, appended after
    // whatever preset body is active. /agent re-resolves the preset from disk;
    // if the context were baked into the preset it would silently vanish at
    // exactly the moment the operator switched agents mid-task.
    Harness h;
    h.provider.PushResponse(TextResponse("ok"));

    SECTION("appended after the preset body; empty preset still carries it") {
        agent::AgentPreset preset;
        preset.system_prompt = "You are a build agent.";
        h.Build(preset, agent::LoopConfig{}, {}, {},
                "## Project context\n\nAlways run the tests.");

        const auto request = h.loop->BuildChatRequest();
        REQUIRE(request.system.has_value());
        CHECK(*request.system ==
              "You are a build agent.\n\n## Project context\n\nAlways run the tests.");
    }
    SECTION("survives SetPreset") {
        agent::AgentPreset preset;
        preset.system_prompt = "first";
        h.Build(preset, agent::LoopConfig{}, {}, {},
                "## Project context\n\nAlways run the tests.");

        agent::AgentPreset replacement;
        replacement.system_prompt = "second";
        h.loop->SetPreset(std::move(replacement));

        const auto request = h.loop->BuildChatRequest();
        REQUIRE(request.system.has_value());
        CHECK(request.system->rfind("second", 0) == 0);
        CHECK(request.system->find("## Project context\n\nAlways run the tests.") !=
              std::string::npos);
    }
    SECTION("stable across rebuilds of the same session") {
        h.Build(agent::AgentPreset{}, agent::LoopConfig{}, {}, {},
                "## Project context\n\nAlways run the tests.");
        const auto first = h.loop->BuildChatRequest();
        const auto second = h.loop->BuildChatRequest();
        CHECK(first.system == second.system);
    }
}

TEST_CASE("a withheld tool is never offered, whatever the preset lists",
          "[agent_loop][withheld]") {
    // A session property (LoopConfig::withheld_tools), not preset config: a
    // preset -- or a later /agent -- cannot buy the tool back.
    Harness h;
    h.AddTool("spawn_subagent");
    h.AddTool("read");
    const auto offered = [&](const std::string& name) {
        for (const auto& t : h.loop->BuildChatRequest().tools) {
            if (t.name == name) return true;
        }
        return false;
    };

    SECTION("nothing withheld: offered") {
        h.Build();
        CHECK(offered("spawn_subagent"));
    }

    SECTION("withheld under an explicit allow-all") {
        agent::LoopConfig config;
        config.withheld_tools = {"spawn_subagent"};
        h.Build(agent::AgentPreset{}, config);
        CHECK_FALSE(offered("spawn_subagent"));
        CHECK(offered("read"));
    }

    SECTION("withheld when the preset names it explicitly") {
        agent::AgentPreset preset;
        preset.tools = {"spawn_subagent", "read"};
        agent::LoopConfig config;
        config.withheld_tools = {"spawn_subagent"};
        h.Build(preset, config);
        CHECK_FALSE(offered("spawn_subagent"));
    }
}

TEST_CASE("an aliased withheld tool is withheld under its surface name too",
          "[agent_loop][withheld]") {
    Harness h;
    h.registry.SetAttribution("subagents");
    h.AddTool("spawn_subagent");
    h.registry.ClearAttribution();
    h.AddTool("read");
    h.registry.ApplyAliases({{"subagents.spawn_subagent", "delegate"}});
    REQUIRE(h.registry.OriginalNameFor("delegate") == "spawn_subagent");
    const auto names = [&] {
        std::vector<std::string> out;
        for (const auto& t : h.loop->BuildChatRequest().tools) out.push_back(t.name);
        return out;
    };

    SECTION("not withheld: offered under its alias") {
        h.Build();
        const auto offered = names();
        CHECK(std::find(offered.begin(), offered.end(), "delegate") != offered.end());
    }
    SECTION("withheld by its declared name: gone under the alias too") {
        agent::LoopConfig config;
        config.withheld_tools = {"spawn_subagent"};
        h.Build(agent::AgentPreset{}, config);
        const auto offered = names();
        CHECK(std::find(offered.begin(), offered.end(), "delegate") == offered.end());
        CHECK(std::find(offered.begin(), offered.end(), "read") != offered.end());
    }
}

TEST_CASE("a call to a withheld tool is refused without running it", "[agent_loop][withheld]") {
    // Never offered, so a call is the model reaching past its tools array:
    // answered like an unknown tool, before any gate, and the tool never runs.
    Harness h;
    auto& spawn = h.AddTool("spawn_subagent");
    h.provider.PushResponse(ToolUseResponse("t1", "spawn_subagent", {{"task", "x"}}));
    h.provider.PushResponse(TextResponse("done"));
    agent::LoopConfig config;
    config.withheld_tools = {"spawn_subagent"};
    h.Build(agent::AgentPreset{}, config);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(spawn.calls.empty());
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 1);
    CHECK(ResultOf(results_message, 0).is_error);
}

TEST_CASE("a call to a tool-source tool the session never activated is refused",
          "[agent_loop][withheld]") {
    // Regression: the registry resolves every published tool, so a session
    // whose preset activated no SDK toolset ran a guessed `sdk__calc__add`
    // under that toolset's allow default. Only an active group's tools run.
    Harness h;
    REQUIRE(h.registry.ReserveNamespace("sdk__"));
    auto owned = std::make_unique<FakeTool>("sdk__calc__add");
    FakeTool& add = *owned;
    std::vector<std::unique_ptr<tools::Tool>> batch;
    batch.push_back(std::move(owned));
    h.registry.ReplaceGroupTools("sdk__calc__", std::move(batch));
    REQUIRE(h.registry.GroupOf("sdk__calc__add") == "sdk__calc__");
    for (const char* id : {"t1", "t2"}) {
        h.provider.PushResponse(ToolUseResponse(id, "sdk__calc__add", {{"a", 1}}));
        h.provider.PushResponse(TextResponse("done"));
    }
    h.Build();

    h.loop->RunTurn(UserText("go"));
    CHECK(add.calls.empty());
    CHECK(ResultOf(h.store.messages[2], 0).is_error);

    // Activated, it runs.
    h.loop->SetToolGroups({"sdk__calc__"});
    h.loop->RunTurn(UserText("again"));
    CHECK(add.calls.size() == 1);
}

TEST_CASE("preset tool definition overrides replace the static definition",
          "[agent_loop][preset]") {
    // The registry's builders freeze a per-preset definition onto the preset;
    // the loop's whole job is the name-for-name swap. Whatever the tool's
    // spec() advertises must not survive an override.
    Harness h;
    h.AddTool("read");

    agent::AgentPreset preset;
    llm::ToolDefinition overridden;
    overridden.name = "read";
    overridden.description = "PRESET-SCOPED READ DESCRIPTION";
    overridden.input_schema = nlohmann::json{{"type", "object"}};
    preset.tool_definition_overrides["read"] = std::move(overridden);
    h.Build(preset);

    const auto request = h.loop->BuildChatRequest();
    REQUIRE(request.tools.size() == 1);
    CHECK(request.tools[0].name == "read");
    CHECK(request.tools[0].description == "PRESET-SCOPED READ DESCRIPTION");
}

TEST_CASE("max_turns bounds a subagent", "[agent_loop][subagent]") {
    Harness h;
    h.AddTool("read");
    for (int i = 0; i < 10; ++i) {
        h.provider.PushResponse(ToolUseResponse("tu" + std::to_string(i), "read"));
    }
    agent::AgentPreset preset;
    h.Build(preset, agent::LoopConfig{.max_turns = 3});

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.hit_max_turns);
    // Two rounds that ran, the last round's nudge -- a normal request after
    // the notice, its call refused -- and the yank, tools off: the call the
    // scripted backend made anyway neither ran nor counts as the answer.
    REQUIRE(h.provider.call_count() == 4);
    const auto& requests = h.provider.requests();
    CHECK(requests[2].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(llm::TextOf(requests[2].messages.back()).starts_with(common::kFinalRoundTag));
    const auto& refused = std::get<llm::ToolResultBlock>(requests[3].messages.back().content.at(0));
    CHECK(std::get<llm::TextBlock>(refused.content.at(0)).text ==
          "Not run: this turn's tool-round budget is spent. Answer now from what you have.");
    CHECK(requests[3].tool_choice.kind == llm::ToolChoiceKind::None);
    CHECK(OfferedTools(requests[3]) == OfferedTools(requests[2]));
    CHECK(result.final_text.empty());
}

TEST_CASE("a bounded loop's final round answers in text", "[agent_loop][subagent]") {
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    h.provider.PushResponse(TextResponse("found two of three; the third is unverified"));
    agent::AgentPreset preset;
    h.Build(preset, agent::LoopConfig{.max_turns = 2});

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.hit_max_turns);
    CHECK(result.final_text == "found two of three; the third is unverified");
    CHECK(h.provider.call_count() == 2);
}

TEST_CASE("a tool_choice_required preset's last round asks for the call that submits",
          "[agent_loop][subagent]") {
    // Its only way to answer is a tool call (a node's submit_result): the
    // last round keeps its request -- tools and the demanded call -- and the
    // notice asks for that call.
    Harness h;
    h.AddTool("read");
    h.AddTool("submit").set_turn_result(nlohmann::json(1));
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    h.provider.PushResponse(ToolUseResponse("tu1", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    h.Build(preset, agent::LoopConfig{.max_turns = 2});

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.hit_max_turns);
    CHECK(h.provider.call_count() == 2);
    const auto& requests = h.provider.requests();
    for (const auto& request : requests) {
        CHECK(request.tool_choice.kind == llm::ToolChoiceKind::Required);
    }
    // The last round is announced -- with its tools, asking for the call that
    // submits the answer -- and only the last.
    CHECK_FALSE(llm::TextOf(requests.front().messages.back()).starts_with(common::kFinalRoundTag));
    const std::string notice = llm::TextOf(requests.back().messages.back());
    CHECK(notice.starts_with(common::kFinalRoundTag));
    CHECK(notice.find("through the tool that submits it") != std::string::npos);
    // A strict schema has no room for a gap: no "partial is valid", and the
    // failure exit is named instead of an invented value.
    CHECK(notice.find("partial answer") == std::string::npos);
    CHECK(notice.find("Never invent a value") != std::string::npos);
    CHECK(notice.find("if you have one") != std::string::npos);
}

TEST_CASE("narration riding a tool_choice preset's last-round call is not its answer",
          "[agent_loop][subagent]") {
    // The last round keeps its tools; a call there that is not the
    // submission is refused, and the yank (tools off) is answered with a call
    // the backend makes anyway. The text beside the refused call is
    // narration, and a parent would otherwise get it as a wrap-up report.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    llm::ChatResponse last = ToolUseResponse("tu1", "read");
    last.content.insert(last.content.begin(), llm::TextBlock{"let me check one more file"});
    h.provider.PushResponse(std::move(last));
    // The yank, tools off, answered with a call anyway and text beside it:
    // narration too, not the answer.
    llm::ChatResponse yank = ToolUseResponse("tu2", "read");
    yank.content.insert(yank.content.begin(), llm::TextBlock{"and one more"});
    h.provider.PushResponse(std::move(yank));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    h.Build(preset, agent::LoopConfig{.max_turns = 2});

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.hit_max_turns);
    CHECK(h.provider.call_count() == 3);
    CHECK(result.final_text.empty());
}

TEST_CASE("a preset's steps bound a top-level turn too", "[agent_loop]") {
    // A headless node run (`minimal run`) has no spawn to bound it: the
    // preset's own `steps` does, with the last round for the answer.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    h.provider.PushResponse(TextResponse("the answer"));
    agent::AgentPreset preset;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{});

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.hit_max_turns);
    CHECK(h.provider.call_count() == 2);
    // The nudge: a normal round's request, after the notice.
    const auto& last = h.provider.requests().back();
    CHECK(last.tool_choice.kind == h.provider.requests().front().tool_choice.kind);
    CHECK(llm::TextOf(last.messages.back()).starts_with(common::kFinalRoundTag));
    CHECK(result.final_text == "the answer");
}

TEST_CASE("a cancelled final round reports the cancel, not the ceiling", "[agent_loop][cancel]") {
    // hit_max_turns was set before the final call, so a cancel landing in it
    // reported "hit the ceiling" -- a headless run exited 2, truncated,
    // instead of 4. The cancel lands here from the final round's compaction,
    // the last step before its provider call.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu0", "read"));
    // Streamed, so the fake sees the cancelled sink and stops like a real
    // provider: a partial response, stop reason Cancelled.
    h.provider.PushResponse(TextResponse("never delivered"),
                            {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}}});
    auto compactor = [&h](std::span<const llm::Message>, llm::LlmProvider&,
                          const agent::CompactionRequest&) {
        h.cancel_flag = true;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    agent::AgentPreset preset;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(10)},
            compactor);

    const auto result = h.loop->RunTurn(UserText("do a task"));

    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    CHECK_FALSE(result.hit_max_turns);
}

TEST_CASE("compaction fires past the threshold and never touches the store",
          "[agent_loop][compaction]") {
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));
    h.provider.PushResponse(TextResponse("three"));

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    // TextResponse reports 10 in + 5 out = occupancy 15.
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(10)},
            compactor);

    h.loop->RunTurn(UserText("a"));
    const std::size_t store_after_first = h.store.messages.size();
    h.loop->RunTurn(UserText("b"));

    CHECK(compactions >= 1);
    // Compaction rewrites only the in-memory working set. The durable record
    // keeps every message, so scrollback is unaffected however often it runs.
    CHECK(h.store.messages.size() > store_after_first);
}

TEST_CASE("compaction trigger sees input the last usage report predates",
          "[agent_loop][compaction]") {
    // The backend's report describes the PREVIOUS request: a big message
    // appended since is invisible to it. The estimate catches it.
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    // TextResponse reports occupancy 15, well under the trigger.
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(500)},
            compactor);

    h.loop->RunTurn(UserText("a"));
    CHECK(compactions == 0);
    h.loop->RunTurn(UserText(std::string(8000, 'x')));  // ~2000 tokens by the estimate
    CHECK(compactions >= 1);
}

TEST_CASE("a compaction's summarizer call is billed, between turns too", "[agent_loop][billing]") {
    // The summarizer's request -- often the largest a session makes -- was
    // never priced: its usage stayed in the compactor. /compact runs outside
    // any turn, so it reports through its own channel.
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest& params) {
        llm::Usage usage;
        usage.input_tokens = 5000;
        usage.output_tokens = 300;
        if (params.on_usage) params.on_usage(usage);   // what every compactor does
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    std::vector<agent::BilledCall> billed;
    agent::LoopConfig config;
    config.on_billed_call = [&billed](agent::BilledCall call) { billed.push_back(std::move(call)); };
    h.Build({}, config, compactor);
    h.loop->RunTurn(UserText("a"));
    h.loop->RunTurn(UserText("b"));

    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(billed.size() == 1);
    CHECK(billed[0].purpose == "compaction");
    CHECK(billed[0].model == "test-model");
    CHECK(billed[0].usage.input_tokens == 5000);
    CHECK_FALSE(billed[0].usage_estimated);
}

TEST_CASE("a context-overflow refusal compacts and retries once", "[agent_loop][compaction]") {
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 300000 tokens > 200000 maximum", 400));
    h.provider.PushResponse(TextResponse("two"));

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = true}, compactor);

    h.loop->RunTurn(UserText("a"));
    const auto result = h.loop->RunTurn(UserText("b"));

    CHECK(compactions == 1);
    CHECK(h.provider.call_count() == 3);
    CHECK(result.final_text == "two");
}

namespace {

const llm::ToolResultBlock* ResultFor(const InMemoryHistoryStore& store, const std::string& id) {
    for (const auto& message : store.messages) {
        for (const auto& block : message.content) {
            const auto* r = std::get_if<llm::ToolResultBlock>(&block);
            if (r != nullptr && r->tool_use_id == id) return r;
        }
    }
    return nullptr;
}

std::size_t ResultBytes(const llm::ToolResultBlock& result) {
    return std::get<llm::TextBlock>(result.content.front()).text.size();
}

}  // namespace

TEST_CASE("a tool round's results share the room left in the window, headroom kept",
          "[agent_loop][invariant]") {
    // The per-result ceilings are off: this is the room check alone. A 20k
    // window keeps 8192 tokens of compaction headroom, so a round on a
    // near-empty context may add ~(20000 - context - 8192) * 2 bytes.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("big", std::string(100000, 'b')));
    h.registry.Register(std::make_unique<FakeTool>("small", std::string(800, 's')));
    h.provider.PushResponse(MultiToolUseResponse({{"tu-big", "big"}, {"tu-small", "small"}}));
    h.provider.PushResponse(TextResponse("done"));

    agent::AgentPreset preset;
    preset.context_window_tokens = 20000;
    agent::LoopConfig config;
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    h.Build(std::move(preset), config);
    h.loop->RunTurn(UserText("go"));

    const auto* big = ResultFor(h.store, "tu-big");
    const auto* small = ResultFor(h.store, "tu-small");
    REQUIRE(big != nullptr);
    REQUIRE(small != nullptr);
    CHECK(std::get<llm::TextBlock>(small->content.front()).text == std::string(800, 's'));
    CHECK(ResultBytes(*big) < 2 * (20000 - 8192));
    CHECK(std::get<llm::TextBlock>(big->content.front()).text.find("[Output cut to ") !=
          std::string::npos);
    std::ifstream spill(h.project.path() / ".minimal/tool-output/s1/tu-big.result.txt",
                        std::ios::binary);
    const std::string spilled((std::istreambuf_iterator<char>(spill)),
                              std::istreambuf_iterator<char>());
    CHECK(spilled == std::string(100000, 'b'));
}

TEST_CASE("after an overflow, compaction elides tool results until its own request fits",
          "[agent_loop][compaction]") {
    // Regression: the summarizer re-sends the whole history, so an
    // overfilled context made the rescue overflow too and the session could
    // neither continue nor compact. Two rounds that each fit the room
    // measured at bytes/4 add up past the window at 2 bytes a token; the
    // provider refuses, and the compaction must elide before summarizing.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("one", std::string(60000, '1')));
    h.registry.Register(std::make_unique<FakeTool>("two", std::string(30000, '2')));
    h.provider.PushResponse(ToolUseResponse("tu1", "one"));
    h.provider.PushResponse(ToolUseResponse("tu2", "two"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 45000 tokens > 40000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));

    std::size_t one_seen = 0;
    std::size_t two_seen = 0;
    int compactions = 0;
    auto compactor = [&](std::span<const llm::Message> messages, llm::LlmProvider&,
                         const agent::CompactionRequest&) {
        ++compactions;
        for (const auto& message : messages) {
            for (const auto& block : message.content) {
                if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) {
                    (r->tool_use_id == "tu1" ? one_seen : two_seen) = ResultBytes(*r);
                }
            }
        }
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    agent::AgentPreset preset;
    preset.context_window_tokens = 40000;
    agent::LoopConfig config;
    config.auto_compact = true;
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    h.Build(std::move(preset), config, compactor);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(compactions == 1);
    // The largest result was elided before the summarizer saw it; the
    // smaller one stays, since the request fits once the larger is gone.
    CHECK(one_seen < 2000);
    CHECK(two_seen == 30000);
    CHECK(result.final_text == "done");
    // The elision re-seeded the occupancy with an estimate; the report still
    // carries what the backend counted for the last request that succeeded.
    REQUIRE(h.compaction_events.size() == 1);
    CHECK(h.compaction_events.front().reported_tokens_before == 10);
    // The persisted transcript keeps the full text.
    const auto* one = ResultFor(h.store, "tu1");
    REQUIRE(one != nullptr);
    CHECK(ResultBytes(*one) == 60000);
}

namespace {

// A whole-request counter (the estimate's figure, counted whole) that
// records, per call, how many of the request's tool results were elided.
class ElisionWatchingCounter final : public llm::TokenCounter {
public:
    llm::CountBasis Basis() const override { return llm::CountBasis::WholeRequest; }
    std::optional<std::int64_t> Count(const llm::TokenCountInput& input) const override {
        int elided = 0;
        for (const auto& message : input.messages) {
            for (const auto& block : message.content) {
                const auto* r = std::get_if<llm::ToolResultBlock>(&block);
                if (r != nullptr && ResultBytes(*r) < 2000) ++elided;
            }
        }
        elided_per_call.push_back(elided);
        return estimate.Count(input);
    }
    tokens_estimate::EstimateCounter estimate{tokens_estimate::EstimateConfig{}};
    mutable std::vector<int> elided_per_call;
};

}  // namespace

TEST_CASE("the elision counts the request once, then takes off what each result freed",
          "[agent_loop][compaction][tokens][calibration]") {
    // A whole-request count is a call (a count endpoint, a tokenizer
    // server): eliding result after result must not count the request again
    // after each one.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("one", std::string(60000, '1')));
    h.registry.Register(std::make_unique<FakeTool>("two", std::string(50000, '2')));
    h.registry.Register(std::make_unique<FakeTool>("three", std::string(40000, '3')));
    h.provider.PushResponse(ToolUseResponse("tu1", "one"));
    h.provider.PushResponse(ToolUseResponse("tu2", "two"));
    h.provider.PushResponse(ToolUseResponse("tu3", "three"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 45000 tokens > 40000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    auto exact = std::make_shared<ElisionWatchingCounter>();
    llm::TokenCounterRegistry counters;
    counters.Register("exact", exact);
    counters.Register("estimate", std::make_shared<tokens_estimate::EstimateCounter>(
                                      tokens_estimate::EstimateConfig{}));
    agent::AgentPreset preset;
    preset.context_window_tokens = 40000;
    preset.token_counter = "exact";
    agent::LoopConfig config;
    config.auto_compact = true;
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    config.token_counters = &counters;
    h.Build(std::move(preset), config, compactor);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.final_text == "done");
    // Two results had to go (150k bytes at the overflow's doubled count is
    // ~75k tokens; without the largest, ~45k; without the next, ~20k, under
    // the 36k the headroom leaves). The request was counted before the
    // first and after the last, never between. (After the fold the kept
    // tail is counted again, elided result and all.)
    const auto& calls = exact->elided_per_call;
    const auto both = std::find(calls.begin(), calls.end(), 2);
    REQUIRE(both != calls.end());
    CHECK(std::find(calls.begin(), both, 1) == both);
}

TEST_CASE("after an overflow with nothing to count it by, the largest result still goes",
          "[agent_loop][compaction][tokens]") {
    // No token counter: the last report predates what overflowed and the
    // size is unknown, so the rescue cannot elide "until it fits" -- but the
    // provider said it does not, and the summarizer resends it all.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("one", std::string(60000, '1')));
    h.registry.Register(std::make_unique<FakeTool>("two", std::string(30000, '2')));
    h.provider.PushResponse(ToolUseResponse("tu1", "one"));
    h.provider.PushResponse(ToolUseResponse("tu2", "two"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 45000 tokens > 40000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));

    std::size_t one_seen = 0;
    std::size_t two_seen = 0;
    auto compactor = [&](std::span<const llm::Message> messages, llm::LlmProvider&,
                         const agent::CompactionRequest&) {
        for (const auto& message : messages) {
            for (const auto& block : message.content) {
                if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) {
                    (r->tool_use_id == "tu1" ? one_seen : two_seen) = ResultBytes(*r);
                }
            }
        }
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    agent::AgentPreset preset;
    preset.context_window_tokens = 40000;
    agent::LoopConfig config;
    config.auto_compact = true;
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    config.token_counter = "";
    h.Build(std::move(preset), config, compactor);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(one_seen < 2000);
    CHECK(two_seen == 30000);
    CHECK(result.final_text == "done");
}

namespace {

// The tu1 result's size in the last request sent; nullopt when absent.
std::optional<std::size_t> ResentResultBytes(const FakeLlmProvider& provider, const std::string& id) {
    const auto& resent = provider.requests().back();
    for (const auto& message : resent.messages) {
        for (const auto& block : message.content) {
            const auto* r = std::get_if<llm::ToolResultBlock>(&block);
            if (r != nullptr && r->tool_use_id == id) return ResultBytes(*r);
        }
    }
    return std::nullopt;
}

}  // namespace

TEST_CASE("an overflow whose summarizer fails still resends what it elided to fit",
          "[agent_loop][compaction][regression]") {
    // The elision before the summarizer shrank the context; a summarizer
    // that then returns nothing must not turn that into the turn's failure.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("one", std::string(60000, '1')));
    h.registry.Register(std::make_unique<FakeTool>("two", std::string(30000, '2')));
    h.provider.PushResponse(ToolUseResponse("tu1", "one"));
    h.provider.PushResponse(ToolUseResponse("tu2", "two"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 45000 tokens > 40000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) -> std::optional<agent::CompactionResult> {
        return std::nullopt;
    };
    agent::AgentPreset preset;
    preset.context_window_tokens = 40000;
    agent::LoopConfig config;
    config.auto_compact = true;
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    h.Build(std::move(preset), config, compactor);

    agent::TurnResult result;
    REQUIRE_NOTHROW(result = h.loop->RunTurn(UserText("go")));
    CHECK(result.final_text == "done");
    const auto resent = ResentResultBytes(h.provider, "tu1");
    REQUIRE(resent.has_value());
    CHECK(*resent < 2000);
}

TEST_CASE("a compaction failed earlier in the turn still lets an overflow elide",
          "[agent_loop][compaction][regression]") {
    // The turn's first compaction fails (the summarizer returns nothing),
    // which latches the summarizer off for the turn. The provider then
    // refuses the request as too large: the rescue must still elide the
    // oversized result and resend.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("one", std::string(60000, '1')));
    h.provider.PushResponse(ToolUseResponse("tu1", "one"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 45000 tokens > 40000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));
    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        ++compactions;
        return std::nullopt;
    };
    agent::AgentPreset preset;
    preset.context_window_tokens = 40000;
    agent::LoopConfig config{.auto_compact = true, .compaction_trigger = FixedTrigger(10)};
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    h.Build(std::move(preset), config, compactor);

    agent::TurnResult result;
    REQUIRE_NOTHROW(result = h.loop->RunTurn(UserText("go")));
    CHECK(compactions == 1);  // the latch holds: the summarizer ran once
    CHECK(result.final_text == "done");
    const auto resent = ResentResultBytes(h.provider, "tu1");
    REQUIRE(resent.has_value());
    CHECK(*resent < 2000);
}

TEST_CASE("after an overflow, the summarizer's output cap fits the conservative estimate",
          "[agent_loop][compaction][regression]") {
    // The elision measures the overflowed context at 2 bytes a token; the
    // summarizer's max_tokens must leave room on the same basis, or input
    // plus output overflows the window again.
    Harness h;
    h.registry.Register(std::make_unique<FakeTool>("one", std::string(60000, '1')));
    h.registry.Register(std::make_unique<FakeTool>("two", std::string(30000, '2')));
    h.provider.PushResponse(ToolUseResponse("tu1", "one"));
    h.provider.PushResponse(ToolUseResponse("tu2", "two"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 45000 tokens > 40000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));
    std::optional<int> summarizer_cap;
    std::int64_t history_bytes = 0;
    auto compactor = [&](std::span<const llm::Message> messages, llm::LlmProvider&,
                         const agent::CompactionRequest& request) {
        summarizer_cap = request.max_tokens;
        history_bytes = 0;
        for (const auto& message : messages) {
            for (const auto& block : message.content) {
                if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) {
                    history_bytes += static_cast<std::int64_t>(ResultBytes(*r));
                }
            }
        }
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    agent::AgentPreset preset;
    preset.context_window_tokens = 40000;
    preset.max_tokens = 30000;
    agent::LoopConfig config;
    config.auto_compact = true;
    config.max_tool_result_bytes = 0;
    config.max_tool_result_window_percent = 0;
    h.Build(std::move(preset), config, compactor);

    h.loop->RunTurn(UserText("go"));
    REQUIRE(summarizer_cap.has_value());
    // The tool results alone, at 2 bytes a token, plus the cap fit the window.
    CHECK(*summarizer_cap + history_bytes / 2 <= 40000);
}

TEST_CASE("an unrelated request error is not mistaken for an overflow", "[agent_loop][compaction]") {
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError, "invalid model", 400));

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = true}, compactor);

    h.loop->RunTurn(UserText("a"));
    CHECK_THROWS_AS(h.loop->RunTurn(UserText("b")), llm::LlmError);
    CHECK(compactions == 0);
}

TEST_CASE("a zero-usage turn seeds occupancy from the request estimate",
          "[agent_loop][compaction]") {
    // The OpenAI-compatible proxy gap: the backend reports usage 0, which
    // used to zero the occupancy and silently disarm the compaction trigger
    // for the whole session. With a token counter, the turn is flagged and
    // the counter's figure for the request arms the trigger instead.
    Harness h;
    h.AddTool("read");

    llm::ChatResponse zero_tool = ToolUseResponse("tu1", "read");
    zero_tool.usage = llm::Usage{};
    llm::ChatResponse zero_text = TextResponse("done");
    zero_text.usage = llm::Usage{};

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    // The trigger sits above the fixed context (tool schemas) and below the
    // estimate of this context (fixed + a ~100-token user message): the
    // estimate crosses it, the all-zero report does not -- the test fails if
    // the estimate never lands.
    h.Build({}, agent::LoopConfig{.auto_compact = true,
                                  .compaction_trigger = FixedTrigger(50)},
            compactor);
    h.provider.PushResponse(zero_tool);
    h.provider.PushResponse(zero_text);

    const agent::TurnResult result = h.loop->RunTurn(UserText(std::string(400, 'g')));

    CHECK(result.usage_estimated);
    // The estimate is mirrored into the wire usage so the status bar can
    // render; cost pricing keys off the flag, not the fields.
    CHECK(result.last_usage.input_tokens > 0);
    CHECK(compactions >= 1);
}

TEST_CASE("with no token counter an all-zero round is recorded as reported",
          "[agent_loop][compaction]") {
    Harness h;
    h.AddTool("read");

    llm::ChatResponse zero_tool = ToolUseResponse("tu1", "read");
    zero_tool.usage = llm::Usage{};
    llm::ChatResponse zero_text = TextResponse("done");
    zero_text.usage = llm::Usage{};

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = true,
                                  .compaction_trigger = FixedTrigger(2),
                                  .token_counter = ""},
            compactor);
    h.provider.PushResponse(zero_tool);
    h.provider.PushResponse(zero_text);

    const agent::TurnResult result = h.loop->RunTurn(UserText("go"));

    CHECK_FALSE(result.usage_estimated);
    CHECK(result.last_usage.input_tokens == 0);
    CHECK(compactions == 0);   // occupancy stayed 0, below the trigger of 2
    // No estimate, but the rounds still went unreported: not a whole bill.
    CHECK_FALSE(result.turn_usage_fully_reported);
}

TEST_CASE("an all-zero round makes the turn's sum a lower bound with no token counter",
          "[agent_loop][usage][invariant]") {
    // The flag keys on what the backend reported, not on whether an estimate
    // replaced it: otherwise one reported round plus one all-zero round
    // priced as an exact figure whenever nothing counted the zero round.
    Harness h;
    h.AddTool("read");
    llm::ChatResponse reported = ToolUseResponse("tu1", "read");
    reported.usage = llm::Usage{1000, 10, 0, 0};
    llm::ChatResponse zero = TextResponse("done");
    zero.usage = llm::Usage{};
    h.Build({}, agent::LoopConfig{.token_counter = ""});
    h.provider.PushResponse(reported);
    h.provider.PushResponse(zero);

    const agent::TurnResult result = h.loop->RunTurn(UserText("go"));

    CHECK(result.turn_usage.input_tokens == 1000);
    CHECK_FALSE(result.turn_usage_fully_reported);
}

TEST_CASE("every provider round reports its usage before the turn ends",
          "[agent_loop][usage]") {
    // The live-cost seam: a cost tracker prices each round AS IT LANDS, not
    // at turn end -- a turn (or a subagent it spawned) can run for minutes,
    // and the round sums are what the turn record must carry too (each round
    // is a separately-billed request).
    Harness h;
    h.AddTool("read");

    llm::ChatResponse round1 = ToolUseResponse("tu1", "read");
    round1.usage = llm::Usage{1000, 10, 0, 0};
    llm::ChatResponse round2 = TextResponse("done");
    round2.usage = llm::Usage{2000, 20, 5, 0};

    std::vector<agent::RoundUsage> rounds;
    h.Build({}, agent::LoopConfig{.on_provider_round = [&rounds](agent::RoundUsage round) {
        rounds.push_back(std::move(round));
    }});
    h.provider.PushResponse(round1);
    h.provider.PushResponse(round2);

    const agent::TurnResult result = h.loop->RunTurn(UserText("go"));

    REQUIRE(rounds.size() == 2);
    CHECK(rounds[0].model == "test-model");
    CHECK(rounds[0].usage.input_tokens == 1000);
    CHECK(rounds[0].usage.output_tokens == 10);
    CHECK_FALSE(rounds[0].usage_estimated);
    CHECK(rounds[1].usage.input_tokens == 2000);
    CHECK(rounds[1].usage.cache_read_input_tokens == 5);
    // The turn's billing shape: the across-rounds sum.
    CHECK(result.turn_usage.input_tokens == 3000);
    CHECK(result.turn_usage.output_tokens == 30);
    CHECK(result.turn_usage.cache_read_input_tokens == 5);
    CHECK(result.turn_usage_fully_reported);
}

TEST_CASE("every billed request names the provider that served it", "[agent_loop][usage]") {
    // A pricing observer tells a cloud platform from a local server serving
    // the same model id by the provider: its entry, its url, and the row its
    // listing reported. Rounds, the turn, the round gates and the summarizer
    // call all carry it -- the summarizer's being compaction_model's.
    Harness h;
    h.AddTool("read");
    agent::AgentPreset preset;
    preset.compression_prompt = "SUMMARIZE";
    preset.model_ref = common::ModelRef{"local", "test-model"};
    preset.provider.base_url = "http://localhost:8080/v1";
    preset.model_listing = std::make_shared<const nlohmann::json>(
        nlohmann::json{{"pricing", {{"prompt", "0"}, {"completion", "0"}}}});
    std::vector<agent::RoundUsage> rounds;
    std::vector<agent::BilledCall> billed;
    agent::LoopConfig config;
    config.on_provider_round = [&rounds](agent::RoundUsage round) {
        rounds.push_back(std::move(round));
    };
    config.on_billed_call = [&billed](agent::BilledCall call) { billed.push_back(std::move(call)); };
    auto cheap = std::make_shared<FakeLlmProvider>();
    agent::LoopConfig::CompactionModel compaction;
    compaction.provider = cheap;
    compaction.model_name = "small-model";
    compaction.billed_provider =
        agent::RequestProvider{"cheap", "https://api.openai.com/v1", nullptr};
    config.compaction_model = std::move(compaction);
    const auto listing = preset.model_listing;
    h.Build(std::move(preset), config, &agent::compact_messages);
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("done"));

    const agent::TurnResult result = h.loop->RunTurn(UserText("go"));

    REQUIRE(rounds.size() == 2);
    for (const auto& round : rounds) {
        CHECK(round.model == "test-model");
        CHECK(round.provider.name == "local");
        CHECK(round.provider.url == "http://localhost:8080/v1");
        CHECK(round.provider.listing == listing);  // shared, not copied
    }
    CHECK(result.provider.name == "local");
    CHECK(result.provider.listing == listing);

    h.provider.PushResponse(TextResponse("again"));
    h.loop->RunTurn(UserText("more"));
    cheap->PushResponse(TextResponse("[summary]"));
    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(billed.size() == 1);
    CHECK(billed[0].model == "small-model");
    CHECK(billed[0].provider.name == "cheap");
    CHECK(billed[0].provider.url == "https://api.openai.com/v1");
}

TEST_CASE("an estimated round contributes no tokens and clears the fully-reported flag",
          "[agent_loop][usage][invariant]") {
    // The zero-usage proxy gap: the token counter's figure is mirrored into the
    // round's usage fields so the status bar can render, but a cost consumer
    // must see the FLAG and keep the fabricated count out of the bill.
    Harness h;
    h.AddTool("read");

    llm::ChatResponse reported = ToolUseResponse("tu1", "read");
    reported.usage = llm::Usage{1000, 10, 0, 0};
    llm::ChatResponse estimated = TextResponse("done");
    estimated.usage = llm::Usage{};  // the backend reported nothing: the proxy gap

    std::vector<agent::RoundUsage> rounds;
    h.Build({}, agent::LoopConfig{.on_provider_round =
                                      [&rounds](agent::RoundUsage round) {
                                          rounds.push_back(std::move(round));
                                      }});
    h.provider.PushResponse(reported);
    h.provider.PushResponse(estimated);

    const agent::TurnResult result = h.loop->RunTurn(UserText("go"));

    REQUIRE(rounds.size() == 2);
    CHECK(rounds[1].usage_estimated);
    CHECK(result.turn_usage.input_tokens == 1000);   // only the reported round
    CHECK(result.turn_usage.output_tokens == 10);
    CHECK_FALSE(result.turn_usage_fully_reported);
}

TEST_CASE("a turn that throws hands over what its rounds billed, once",
          "[agent_loop][usage][invariant]") {
    // A rate limit or a quota refusal after N rounds: RunTurn's result dies in
    // the unwind, but the N rounds were billed. Dropping them recorded a
    // 4,000-round failed turn as $0. The hand-over carries the billing fields
    // only -- the turn still reads as a failure.
    Harness h;
    h.AddTool("read");
    llm::ChatResponse round1 = ToolUseResponse("tu1", "read");
    round1.usage = llm::Usage{1000, 10, 0, 0};
    llm::ChatResponse round2 = ToolUseResponse("tu2", "read");
    round2.usage = llm::Usage{2000, 20, 7, 3};
    h.Build();
    h.provider.PushResponse(round1);
    h.provider.PushResponse(round2);
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::AuthError, "quota exceeded", 403));

    CHECK_THROWS_AS(h.loop->RunTurn(UserText("go")), llm::LlmError);
    const agent::TurnResult failed = h.loop->TakeFailedTurn();
    CHECK(failed.model == "test-model");
    CHECK(failed.provider_calls == 2);
    CHECK(failed.turn_usage.input_tokens == 3000);
    CHECK(failed.turn_usage.output_tokens == 30);
    CHECK(failed.turn_usage.cache_read_input_tokens == 7);
    CHECK(failed.turn_usage.cache_creation_input_tokens == 3);
    // A lower bound: the request that failed may have billed as well.
    CHECK_FALSE(failed.turn_usage_fully_reported);
    CHECK(failed.tool_names_invoked == std::vector<std::string>{"read", "read"});
    // Still a failure: no stop reason, no text, no occupancy snapshot.
    CHECK(failed.stop_reason == llm::StopReason::Unknown);
    CHECK(failed.final_text.empty());
    CHECK(failed.last_usage.input_tokens == 0);

    // Handed over ONCE: a second take is empty, so a later failure can never
    // report this turn's rounds again.
    const agent::TurnResult again = h.loop->TakeFailedTurn();
    CHECK(again.provider_calls == 0);
    CHECK(again.turn_usage.input_tokens == 0);
}

TEST_CASE("a turn that fails on its first request hands over zero usage",
          "[agent_loop][usage]") {
    Harness h;
    h.Build();
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::AuthError, "denied", 401));

    CHECK_THROWS_AS(h.loop->RunTurn(UserText("go")), llm::LlmError);
    const agent::TurnResult failed = h.loop->TakeFailedTurn();
    CHECK(failed.provider_calls == 0);
    CHECK(failed.turn_usage.input_tokens == 0);
    CHECK(failed.turn_usage.output_tokens == 0);
    CHECK(failed.turn_usage.cache_read_input_tokens == 0);
    CHECK(failed.turn_usage.cache_creation_input_tokens == 0);
    CHECK(failed.stop_reason == llm::StopReason::Unknown);
}

TEST_CASE("a turn that succeeds leaves nothing to take", "[agent_loop][usage]") {
    // An untaken hand-over from an earlier failure must not survive into a
    // later turn: RunTurn clears it.
    Harness h;
    llm::ChatResponse first = TextResponse("x");
    first.usage = llm::Usage{500, 5, 0, 0};
    h.Build();
    h.provider.PushResponse(first);
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::AuthError, "denied", 401));
    h.provider.PushResponse(TextResponse("ok"));

    (void)h.loop->RunTurn(UserText("one"));
    CHECK_THROWS_AS(h.loop->RunTurn(UserText("two")), llm::LlmError);  // never taken
    (void)h.loop->RunTurn(UserText("three"));
    const agent::TurnResult empty = h.loop->TakeFailedTurn();
    CHECK(empty.provider_calls == 0);
    // An empty take is still a failed turn's result: never "fully reported".
    CHECK_FALSE(empty.turn_usage_fully_reported);
}

TEST_CASE("compaction re-seeds the occupancy estimate", "[agent_loop][compaction][invariant]") {    // The fold halves the working set, but the accumulator still described the
    // pre-fold context -- so the next MaybeCompact, the same turn's next tool
    // cycle, fired on a number that no longer existed: a manual /compact was
    // guaranteed one spurious second summarization on the turn after it.
    // Reseeding in Compact() makes the post-fold estimate what arms the
    // trigger; removing the reseed makes this count 2.
    Harness h;
    h.AddTool("read");
    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    // The seed stays under the trigger; the pre-fold occupancy comes from the
    // response's reported usage (105), which the stale estimate would keep
    // applying after the fold.
    std::vector<llm::Message> seeded = {UserText(std::string(20, 'o')),
                                        llm::Message{llm::Role::Assistant,
                                                     {llm::TextBlock{std::string(20, 'a')}}}};
    auto big_usage_tool_use = testing::ToolUseResponse("call-1", "read");
    big_usage_tool_use.usage.input_tokens = 100;
    h.provider.PushResponse(big_usage_tool_use);       // occupancy 105: compacts
    h.provider.PushResponse(TextResponse("done"));     // occupancy 15: below the trigger
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(40)},
            compactor, agent::ResumeSeed{.history = std::move(seeded)});

    h.loop->RunTurn(UserText("go"));

    CHECK(compactions == 1);
    CHECK(h.provider.call_count() == 2);
}

TEST_CASE("the occupancy estimate covers the system prompt and the tools array",
          "[agent_loop][compaction][invariant]") {
    // Backend ground truth counts the system prompt and every tool schema; the
    // history-only seed excluded both, so a session whose context was mostly
    // instructions under-triggered compaction -- contradicting what the
    // seeding comment claimed. A large system prompt alone now crosses the
    // trigger before the first provider call; removing it from the estimate
    // makes this compaction never happen.
    Harness h;
    h.AddTool("read");
    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    // ~100 tokens of history under a trigger of 550: only the ~500-token
    // system prompt on top of it crosses the trigger. (The trigger must sit
    // above the system prompt itself -- below it, compaction could never get
    // under the trigger and the floor guard refuses to run.)
    std::vector<llm::Message> seeded = {UserText(std::string(200, 'x')),
                                        UserText(std::string(200, 'y'))};
    agent::AgentPreset preset;
    preset.system_prompt = std::string(2000, 's');
    h.provider.PushResponse(TextResponse("done"));
    h.Build(preset, agent::LoopConfig{.auto_compact = true,
                                      .compaction_trigger = FixedTrigger(550)},
            compactor, agent::ResumeSeed{.history = std::move(seeded)});

    h.loop->RunTurn(UserText("go"));

    CHECK(compactions == 1);
}

TEST_CASE("a successful compaction persists a checkpoint with a correct boundary",
          "[agent_loop][compaction][checkpoint]") {
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));
    h.provider.PushResponse(TextResponse("three"));

    int summaries = 0;
    auto compactor = [&summaries](std::span<const llm::Message>, llm::LlmProvider&,
                                  const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[summary-" + std::to_string(++summaries) + "]"),
                                       0};
    };
    // TextResponse reports 10 in + 5 out = occupancy 15.
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(10)},
            compactor);

    h.loop->RunTurn(UserText("a"));
    REQUIRE_FALSE(h.store.checkpoint_boundary.has_value());
    CHECK_FALSE(h.store.checkpoint_cleared);

    h.loop->RunTurn(UserText("b"));
    // Manual, not a third-turn auto compaction: an auto trigger firing again
    // right after an auto compaction is halted by design (MaybeCompact).
    REQUIRE(h.loop->CompactNow().has_value());
    h.loop->RunTurn(UserText("c"));

    // The fake store assigns seq = row index, so the transcript is
    // {a=0, one=1, b=2, two=3, c=4, three=5}. Turn two compacted [a] into
    // summary-1 (checkpoint covers seq <= 0). The manual compaction folded
    // [summary-1, one] -- one synthetic head, one persisted message -- into
    // summary-2, extending coverage to seq <= 1.
    REQUIRE(h.store.checkpoint_boundary.has_value());
    CHECK(*h.store.checkpoint_boundary == 1);
    CHECK(h.store.checkpoint_summary.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(h.store.checkpoint_summary.content[0]).text == "[summary-2]");
    // The transcript itself was never touched: six real messages.
    CHECK(h.store.messages.size() == 6);
}

TEST_CASE("a checkpoint-seeded resume replaces the checkpoint with correct arithmetic",
          "[agent_loop][compaction][checkpoint]") {
    Harness h;
    h.provider.PushResponse(TextResponse("one"));

    // Simulates the resume path: [old summary] is synthetic (not in the
    // store); tail1/tail2 are persisted at seq 5 and 6. The seed text is long
    // enough that the bytes/4 occupancy estimate crosses the trigger before
    // the first provider call -- which is the point of the seed.
    const std::string long_text(80, 'x');
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[new summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(10)},
            compactor,
            agent::ResumeSeed{
                .history = {UserText("[old summary]"), UserText(long_text), UserText(long_text)},
                .first_persisted_seq = 5,
                .head_is_summary = true});

    h.loop->RunTurn(UserText("x"));

    // The fold removed 2 messages, one of them the synthetic head, so
    // persisted coverage advances by exactly one: from "starts at 5" to
    // "covers seq <= 5" (tail1). The new summary must be the one persisted --
    // the old summary is superseded, never stacked.
    REQUIRE(h.store.checkpoint_boundary.has_value());
    CHECK(*h.store.checkpoint_boundary == 5);
    CHECK(std::get<llm::TextBlock>(h.store.checkpoint_summary.content[0]).text == "[new summary]");
}

TEST_CASE("clearing the working set clears the checkpoint", "[agent_loop][compaction][checkpoint]") {
    // /clear drops the view, and the checkpoint IS a view: leaving it would
    // make a resume restore a summary of a conversation the user wiped from
    // context instead of reloading the full record the store kept.
    Harness h;
    h.provider.PushResponse(TextResponse("one"));

    const std::string long_text(80, 'x');
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(10)},
            compactor,
            agent::ResumeSeed{.history = {UserText("[old summary]"), UserText(long_text)},
                              .first_persisted_seq = 5,
                              .head_is_summary = true});

    h.loop->RunTurn(UserText("x"));
    REQUIRE(h.store.checkpoint_boundary.has_value());

    h.loop->ClearHistory();
    CHECK(h.store.checkpoint_cleared);
    CHECK_FALSE(h.store.checkpoint_boundary.has_value());
}

TEST_CASE("auto_compact off means no compaction regardless of occupancy",
          "[agent_loop][compaction]") {
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = false, .compaction_trigger = FixedTrigger(1)},
            compactor);

    h.loop->RunTurn(UserText("a"));
    h.loop->RunTurn(UserText("b"));

    CHECK(compactions == 0);
}

TEST_CASE("window-relative triggers resolve against the preset's context window",
          "[agent_loop][compaction]") {
    // The threshold is not config alone: the SAME strategy fires or not
    // depending on the window of the provider entry this session resolved.
    // TextResponse reports 10 in + 5 out. The second turn's request is sized
    // at 12: that report's 10 input plus the reply "one" and the prompt "b",
    // a token each as the estimate counts them (the output is not replayed
    // as counted, so it is not added).
    auto run_with = [](config::CompactionTriggerSettings trigger,
                       std::optional<std::int64_t> window) {
        Harness h;
        h.provider.PushResponse(TextResponse("one"));
        h.provider.PushResponse(TextResponse("two"));

        int compactions = 0;
        auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                        const agent::CompactionRequest&) {
            ++compactions;
            return agent::CompactionResult{UserText("[summary]"), 0};
        };
        agent::AgentPreset preset;
        preset.context_window_tokens = window;
        h.Build(std::move(preset),
                agent::LoopConfig{.auto_compact = true, .compaction_trigger = trigger},
                compactor);
        h.loop->RunTurn(UserText("a"));
        h.loop->RunTurn(UserText("b"));
        return compactions;
    };

    SECTION("percent of window: 50% of 20 = 10, below the request's 12") {
        CHECK(run_with(PercentTrigger(50), 20) >= 1);
    }
    SECTION("percent of window: 80% of 20 = 16, above the request's 12") {
        CHECK(run_with(PercentTrigger(80), 20) == 0);
    }
    SECTION("buffer below window: 20 - 9 = 11, below the request's 12") {
        CHECK(run_with(BufferTrigger(9), 20) >= 1);
    }
    SECTION("buffer below window: 20 - 2 = 18, above the request's 12") {
        CHECK(run_with(BufferTrigger(2), 20) == 0);
    }
}

TEST_CASE("a window-relative trigger with no window never compacts",
          "[agent_loop][compaction][invariant]") {
    // Providers.json entries need not declare context_window_tokens (the seeded
    // file is empty on cold start), so "window-relative trigger, no window" is a
    // real state, not a corner case. The loop must stay inert rather than guess
    // a threshold. The percent is deliberately BELOW the occupancy of 15: a
    // mutation that degrades to "use the percent as a token count" would then
    // fire here and fail this test, instead of passing by arithmetic accident.
    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = PercentTrigger(10)},
            compactor);

    h.loop->RunTurn(UserText("a"));
    h.loop->RunTurn(UserText("b"));

    CHECK(compactions == 0);
    // Same strategy, same occupancy -- only the window differs. 10% of 20 is 2,
    // far below 15, so the window alone is what arms the trigger.
    Harness armed;
    armed.provider.PushResponse(TextResponse("one"));
    armed.provider.PushResponse(TextResponse("two"));
    int armed_compactions = 0;
    auto armed_compactor = [&armed_compactions](std::span<const llm::Message>,
                                                llm::LlmProvider&,
                                                const agent::CompactionRequest&) {
        ++armed_compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    agent::AgentPreset preset;
    preset.context_window_tokens = 20;
    armed.Build(std::move(preset),
                agent::LoopConfig{.auto_compact = true, .compaction_trigger = PercentTrigger(10)},
                armed_compactor);
    armed.loop->RunTurn(UserText("a"));
    armed.loop->RunTurn(UserText("b"));
    CHECK(armed_compactions >= 1);
}

namespace {

// A response whose reported usage stays below the compaction trigger, so a
// compacted turn does not immediately re-fire.
llm::ChatResponse SmallTextResponse(std::string text) {
    llm::ChatResponse response = TextResponse(std::move(text));
    response.usage.input_tokens = 2;
    response.usage.output_tokens = 1;
    return response;
}

// Every tool_use in the working set must have its result and vice versa: a
// compaction cut that separated the two is a hard 400 on both wire formats.
bool ToolPairsIntact(const std::vector<llm::Message>& messages) {
    std::unordered_set<std::string> uses, results;
    for (const auto& message : messages) {
        for (const auto& block : message.content) {
            if (const auto* use = std::get_if<llm::ToolUseBlock>(&block)) uses.insert(use->id);
            if (const auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
                results.insert(result->tool_use_id);
            }
        }
    }
    return uses == results;
}

// The summarizer's request is the session's own plus one appended user
// message carrying the compression prompt verbatim; every prompt these tests
// configure contains "PROMPT" or "OVERRIDE", which no main-turn message does.
// Returns that message's text, or "" for a main-turn request.
std::string CompactionInstruction(const llm::ChatRequest& request) {
    if (request.messages.empty()) return {};
    const auto& last = request.messages.back();
    if (last.role != llm::Role::User || last.content.empty()) return {};
    const auto* text = std::get_if<llm::TextBlock>(&last.content.front());
    if (text == nullptr || (text->text.find("PROMPT") == std::string::npos &&
                            text->text.find("OVERRIDE") == std::string::npos)) {
        return {};
    }
    return text->text;
}

int CountCompactionRequests(const FakeLlmProvider& provider) {
    int count = 0;
    for (const auto& request : provider.requests()) {
        if (!CompactionInstruction(request).empty()) ++count;
    }
    return count;
}

}  // namespace

TEST_CASE("the production compactor runs end to end and never splits a tool pair",
          "[agent_loop][compaction]") {
    Harness h;
    h.AddTool("read");
    agent::AgentPreset preset;
    preset.compression_prompt = "DEFAULT PROMPT";
    // TextResponse/ToolUseResponse report 10 in + 5 out = occupancy 15, past the
    // trigger of 12, so compaction is armed from the second loop iteration on
    // -- and every response stays over it, so the fold can never get under
    // the trigger: iteration 3 halts auto-compaction instead of re-summarizing.
    h.Build(std::move(preset), agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(12)},
            &agent::compact_messages);

    // Main calls: tu1, tu2, tu3, done; the one compaction call interleaves at
    // iteration 2 (the queue is shared, so order matters).
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("SUMMARY ONE"));   // compaction, iter 2
    h.provider.PushResponse(ToolUseResponse("tu2", "read"));
    h.provider.PushResponse(ToolUseResponse("tu3", "read"));
    h.provider.PushResponse(SmallTextResponse("done"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // [summary, A1(tu1), U1(tr1), A2(tu2), U2(tr2), A3(tu3), U3(tr3), A4].
    const auto& history = h.loop->history();
    REQUIRE(history.size() == 8);
    const auto* summary_text = std::get_if<llm::TextBlock>(&history.front().content.front());
    REQUIRE(summary_text != nullptr);
    CHECK(summary_text->text.find("SUMMARY ONE") != std::string::npos);
    // The load-bearing invariant, end to end through the production path: no cut
    // may separate a tool_use from its tool_result.
    CHECK(ToolPairsIntact(history));
    // Compaction rewrites only the working set; the durable record is complete.
    CHECK(h.store.messages.size() == 8);
    // One compaction call, carrying the preset's prompt as its instruction.
    CHECK(CountCompactionRequests(h.provider) == 1);
    for (const auto& request : h.provider.requests()) {
        const std::string instruction = CompactionInstruction(request);
        if (!instruction.empty()) CHECK(instruction == "DEFAULT PROMPT");
    }
    // Then the halt notice, once.
    REQUIRE(h.compaction_events.size() == 2);
    CHECK(h.compaction_events[1].skipped);
}

TEST_CASE("a provider error during compaction leaves history untouched and cools down",
          "[agent_loop][compaction]") {
    Harness h;
    h.AddTool("read");
    agent::AgentPreset preset;
    preset.compression_prompt = "DEFAULT PROMPT";
    h.Build(std::move(preset), agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(12)},
            &agent::compact_messages);

    // Iter 2's compaction attempt hits the error; without the per-turn cooldown it
    // would be retried at iter 3 and consume a step that does not exist, which the
    // fake reports as an exception. The turn must instead complete untouched.
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::Transport, "summarizer down"));
    h.provider.PushResponse(ToolUseResponse("tu2", "read"));
    h.provider.PushResponse(SmallTextResponse("done"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // No summary anywhere: the working set is the full, uncompacted history.
    const auto& history = h.loop->history();
    REQUIRE(history.size() == 6);
    for (const auto& message : history) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                CHECK(text->text.find("SUMMARY") == std::string::npos);
            }
        }
    }
    // Exactly one compaction attempt across the whole turn.
    CHECK(CountCompactionRequests(h.provider) == 1);
}

TEST_CASE("the preset's compression_prompt reaches the summarization request",
          "[agent_loop][compaction]") {
    Harness h;
    h.AddTool("read");
    agent::AgentPreset preset;
    preset.compression_prompt = "OVERRIDE PROMPT";
    h.Build(std::move(preset), agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(12)},
            &agent::compact_messages);

    // Iteration 1's tool call pushes occupancy past the trigger, so iteration 2
    // compacts before its main call.
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("SUMMARY"));  // compaction, iter 2
    h.provider.PushResponse(SmallTextResponse("done"));

    h.loop->RunTurn(UserText("a"));

    REQUIRE(h.provider.requests().size() == 3);
    CHECK(CompactionInstruction(h.provider.requests()[1]).starts_with("OVERRIDE PROMPT"));
    // The summarizer read everything the main call before it had, plus the
    // tool result: the whole history, not only the part it replaced.
    CHECK(h.provider.requests()[1].messages.size() == 4);
}

TEST_CASE("CompactNow with a prompt override uses it for that call only, and a bare "
          "CompactNow keeps the preset's prompt",
          "[agent_loop][compaction]") {
    Harness h;
    agent::AgentPreset preset;
    preset.compression_prompt = "PRESET PROMPT";
    h.Build(std::move(preset), agent::LoopConfig{}, &agent::compact_messages);

    // Two messages of history, the minimum Compact needs to find a cut.
    h.provider.PushResponse(SmallTextResponse("ok"));
    h.loop->RunTurn(UserText("hi"));
    REQUIRE(h.loop->history().size() == 2);

    // The override rides THIS invocation only.
    h.provider.PushResponse(TextResponse("SUMMARY"));
    const auto folded = h.loop->CompactNow("MANUAL OVERRIDE");
    REQUIRE(folded.has_value());
    REQUIRE(h.provider.requests().size() == 2);
    CHECK(CompactionInstruction(h.provider.requests()[1]).starts_with("MANUAL OVERRIDE"));

    // Bare CompactNow falls back to the preset's prompt, untouched by the
    // earlier override.
    h.provider.PushResponse(TextResponse("SUMMARY TWO"));
    REQUIRE(h.loop->CompactNow().has_value());
    CHECK(CompactionInstruction(h.provider.requests()[2]).starts_with("PRESET PROMPT"));
}

TEST_CASE("with no token counter the size is known only from a report",
          "[agent_loop][tokens][invariant]") {
    // token_counter "" counts nothing: every figure the loop sizes a request
    // by is the backend's last report, and unknown before one.
    constexpr std::int64_t kWindow = 1'048'576;
    constexpr int kCap = 943'718;
    const std::string big(440'000, 'x');

    SECTION("the output cap passes through with nothing to clamp against") {
        Harness h;
        h.provider.PushResponse(SmallTextResponse("ok"));
        agent::AgentPreset preset;
        preset.context_window_tokens = kWindow;
        preset.max_tokens = kCap;
        h.Build(std::move(preset), agent::LoopConfig{.token_counter = ""});
        CHECK(h.loop->ContextTokens() == std::nullopt);
        (void)h.loop->RunTurn(UserText(big));
        CHECK(h.provider.requests().front().max_tokens == kCap);
    }
    SECTION("auto-compaction waits for a report, said once, then triggers on it") {
        Harness h;
        int compactions = 0;
        auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                        const agent::CompactionRequest& params) {
            ++compactions;
            // The summarizer is told the reported size.
            CHECK(params.context_tokens == 15);
            return agent::CompactionResult{UserText("[summary]"), 0};
        };
        h.provider.PushResponse(TextResponse("one"));
        h.provider.PushResponse(TextResponse("two"));
        h.Build({},
                agent::LoopConfig{.auto_compact = true,
                                  .compaction_trigger = FixedTrigger(1),
                                  .token_counter = ""},
                compactor,
                agent::ResumeSeed{.history = {UserText("a"), UserText("b"), UserText("c"),
                                              UserText("d")}});
        testing::LogCapture capture;
        (void)h.loop->RunTurn(UserText("e"));
        CHECK(compactions == 0);
        CHECK(capture.Count("the context size is unknown") == 1);
        // TextResponse reports 10 in + 5 out: 15, past the trigger.
        (void)h.loop->RunTurn(UserText("f"));
        CHECK(compactions == 1);
    }
    SECTION("a round gate sees no estimate before the first report, the report after") {
        Harness h;
        h.AddTool("read");
        h.provider.PushResponse(ToolUseResponse("tu0", "read"));
        h.provider.PushResponse(TextResponse("done"));
        agent::RoundGateRegistry gates(minimal::common::DefaultLogger());
        gates.SetAttribution("budget");
        auto gate = std::make_shared<RecordingGate>(0);
        gates.Register(gate);
        gates.ClearAttribution();
        agent::LoopConfig config{.token_counter = ""};
        config.round_gates = &gates;
        h.Build({}, config);
        (void)h.loop->RunTurn(UserText("go"));
        REQUIRE(gate->estimates.size() == 2);
        CHECK(gate->estimates[0] == std::nullopt);
        CHECK(gate->estimates[1] == 15);
    }
}

TEST_CASE("the output cap is clamped to the room the window has left",
          "[agent_loop][invariant]") {
    // OpenRouter reports top_provider.max_completion_tokens as 90% of a 1M
    // window; sent verbatim, input + max_tokens overflowed the window at ~105k
    // of input and every later turn 400'd.
    constexpr std::int64_t kWindow = 1'048'576;
    constexpr int kCap = 943'718;
    const std::string big(440'000, 'x');  // ~110k tokens at bytes/4

    SECTION("a large input shrinks the cap below window - input") {
        Harness h;
        h.provider.PushResponse(SmallTextResponse("ok"));
        agent::AgentPreset preset;
        preset.context_window_tokens = kWindow;
        preset.max_tokens = kCap;
        h.Build(std::move(preset));
        (void)h.loop->RunTurn(UserText(big));
        REQUIRE(h.provider.requests().size() == 1);
        const auto sent = h.provider.requests().front().max_tokens;
        REQUIRE(sent.has_value());
        CHECK(*sent + 110'000 < kWindow);
        CHECK(*sent > 900'000);
    }
    SECTION("a small input keeps the reported cap") {
        Harness h;
        h.provider.PushResponse(SmallTextResponse("ok"));
        agent::AgentPreset preset;
        preset.context_window_tokens = kWindow;
        preset.max_tokens = 4096;
        h.Build(std::move(preset));
        (void)h.loop->RunTurn(UserText("hi"));
        CHECK(h.provider.requests().front().max_tokens == 4096);
    }
    SECTION("no window: the cap passes through") {
        Harness h;
        h.provider.PushResponse(SmallTextResponse("ok"));
        agent::AgentPreset preset;
        preset.max_tokens = kCap;
        h.Build(std::move(preset));
        (void)h.loop->RunTurn(UserText(big));
        CHECK(h.provider.requests().front().max_tokens == kCap);
    }
    SECTION("a full context still sends a positive cap") {
        Harness h;
        h.provider.PushResponse(SmallTextResponse("ok"));
        agent::AgentPreset preset;
        preset.context_window_tokens = 1000;
        preset.max_tokens = 900;
        h.Build(std::move(preset));
        (void)h.loop->RunTurn(UserText(big));
        const auto sent = h.provider.requests().front().max_tokens;
        REQUIRE(sent.has_value());
        CHECK(*sent > 0);
        CHECK(*sent <= 900);
    }
    SECTION("the summarizer request is clamped too") {
        Harness h;
        agent::AgentPreset preset;
        preset.context_window_tokens = kWindow;
        preset.max_tokens = kCap;
        preset.compression_prompt = "SUMMARIZE";
        h.Build(std::move(preset), agent::LoopConfig{}, &agent::compact_messages);
        // What a backend reports for that input: the summarizer's request is
        // sized from it.
        llm::ChatResponse reply = SmallTextResponse("ok");
        reply.usage.input_tokens = 110'000;
        h.provider.PushResponse(reply);
        (void)h.loop->RunTurn(UserText(big));
        h.provider.PushResponse(TextResponse("SUMMARY"));
        REQUIRE(h.loop->CompactNow().has_value());
        REQUIRE(h.provider.requests().size() == 2);
        const auto sent = h.provider.requests()[1].max_tokens;
        REQUIRE(sent.has_value());
        CHECK(*sent + 110'000 < kWindow);
    }
}

TEST_CASE("compaction_model: the summarizer alone runs on the alternate provider, and the "
          "session's own provider is left untouched",
          "[agent_loop][compaction][compaction_model]") {
    Harness h;
    h.AddTool("read");
    agent::AgentPreset preset;
    preset.compression_prompt = "DEFAULT PROMPT";
    agent::LoopConfig config{.auto_compact = true, .compaction_trigger = FixedTrigger(12)};
    auto small_storage = std::make_shared<FakeLlmProvider>();
    FakeLlmProvider* small = small_storage.get();
    config.compaction_model = agent::LoopConfig::CompactionModel{small_storage, "small-model"};

    // Iteration 1's tool call pushes occupancy past the trigger; iteration 2's
    // compaction must go to the SMALL provider, the main call to the main one.
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    small->PushResponse(TextResponse("TINY SUMMARY"));  // compaction, iter 2
    h.provider.PushResponse(SmallTextResponse("done"));

    h.Build(std::move(preset), config, &agent::compact_messages);
    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // The summarization call (identified by its instruction message) happened
    // exactly once, on the small provider, under the small model's name.
    CHECK(CountCompactionRequests(*small) == 1);
    REQUIRE(small->requests().size() == 1);
    CHECK(small->requests()[0].model == "small-model");
    CHECK(CompactionInstruction(small->requests()[0]).starts_with("DEFAULT PROMPT"));
    // The summarizer sticks to the session's own routing key (OpenRouter
    // session_id), even though the small entry supplies its own parameters.
    CHECK(small->requests()[0].session_id == "s1");
    // The session's own provider answered every turn and never saw a
    // compaction request. Under the reference-assignment predecessor, this
    // call ran the small provider's copy-assignment THROUGH the main
    // provider's reference -- corrupting the session's own provider state.
    REQUIRE(h.provider.requests().size() == 2);
    CHECK(CountCompactionRequests(h.provider) == 0);
    for (const auto& request : h.provider.requests()) {
        CHECK(request.model != "small-model");
    }
    // The turn still compacted with the small provider's output.
    const auto& history = h.loop->history();
    REQUIRE_FALSE(history.empty());
    const auto* summary_text =
        std::get_if<llm::TextBlock>(&history.front().content.front());
    REQUIRE(summary_text != nullptr);
    CHECK(summary_text->text.find("TINY SUMMARY") != std::string::npos);
}

TEST_CASE("a queued subagent result lands at a turn boundary", "[agent_loop][subagent]") {
    // Injecting out-of-band could place a user message between a tool_use and
    // its tool_result, which is a hard 400 on both wire formats.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    h.loop->PushInjectedMessage(UserText("[Subagent finished] result"));
    h.loop->RunTurn(UserText("go"));

    // Find the injected message and assert it does not sit between an assistant
    // tool_use and the user tool_result answering it.
    const auto& messages = h.loop->history();
    for (std::size_t i = 0; i < messages.size(); ++i) {
        bool is_injected = false;
        for (const auto& block : messages[i].content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (text->text.rfind("[Subagent finished]", 0) == 0) is_injected = true;
            }
        }
        if (!is_injected || i == 0) continue;

        bool prev_has_pending_tool_use = false;
        for (const auto& block : messages[i - 1].content) {
            if (std::holds_alternative<llm::ToolUseBlock>(block)) prev_has_pending_tool_use = true;
        }
        CHECK_FALSE(prev_has_pending_tool_use);
    }
}

TEST_CASE("an injection queued while idle precedes the first provider call of the next turn",
          "[agent_loop][subagent][background]") {
    // The flush used to happen only at tool-cycle boundaries and turn end, so
    // a completion landing on an IDLE session missed the very turn that should
    // have carried it: the loop built its request, called the provider, and
    // only then appended the message. Turn start is the third flush point.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(SmallTextResponse("ack"));
    h.Build();

    h.loop->PushInjectedMessage(UserText("[Background task bg-1 completed] build passed"));
    h.loop->RunTurn(UserText("go"));

    // Working history: injection before seed.
    const auto& history = h.loop->history();
    REQUIRE(history.size() == 3);
    CHECK(TextOf(history[0]).find("build passed") != std::string::npos);
    CHECK(TextOf(history[1]) == "go");
    // First provider request saw them in the same order.
    REQUIRE(h.provider.requests().size() == 1);
    REQUIRE(h.provider.requests().front().messages.size() == 2);
    CHECK(TextOf(h.provider.requests().front().messages[0]).find("build passed") !=
          std::string::npos);
    CHECK(TextOf(h.provider.requests().front().messages[1]) == "go");
}

TEST_CASE("the seedless wake turn carries only the injected messages", "[agent_loop][subagent]") {
    // SessionParams::wake_on_injection drives the SESSION to call this; the
    // loop-side contract is that a turn with no seed still flushes first and
    // runs to a natural stop.
    Harness h;
    h.AddTool("read");
    h.provider.PushResponse(SmallTextResponse("noticed"));
    h.Build();

    h.loop->PushInjectedMessage(UserText("[Background task bg-2 failed] exit 1"));
    const auto result = h.loop->RunTurn();

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(h.loop->history().size() == 2);  // injection + assistant reply
    CHECK(TextOf(h.loop->history()[0]).find("bg-2 failed") != std::string::npos);
}

TEST_CASE("the skill tool round-trips a lazy-loaded body through the loop", "[agent_loop][skills]") {
    Harness h;
    h.EnableSkills({{"deploy", "Always run the smoke tests first.\n"}});
    // Per-skill gating is the skills plugin's permission model (tested with
    // it); here the core policy allows the read-only tool outright.
    agent::AgentPreset preset;
    preset.system_prompt = "You are a test agent.\n";
    h.provider.PushResponse(ToolUseResponse("tu1", "skill", {{"name", "deploy"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build(std::move(preset));

    const auto result = h.loop->RunTurn(UserText("how do I deploy?"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // ReadOnly: the permission checker is never consulted for a skill load.
    CHECK(h.checker.seen.empty());
    // user, assistant(tool_use), user(tool_result), assistant(text)
    REQUIRE(h.store.messages.size() == 4);
    REQUIRE(h.store.messages[2].content.size() == 1);
    const auto* block = std::get_if<llm::ToolResultBlock>(&h.store.messages[2].content.front());
    REQUIRE(block != nullptr);
    CHECK_FALSE(block->is_error);
    REQUIRE(block->content.size() == 1);
    const std::string text = std::get<llm::TextBlock>(block->content.front()).text;
    // The body arrives prefixed by the skill-directory header.
    CHECK(text.starts_with("skill directory: "));
    CHECK(text.ends_with("Always run the smoke tests first.\n"));
}

TEST_CASE("an empty-named per-preset definition withholds the tool from the request",
          "[agent_loop]") {
    // The generic form of "no skill allowed -> no skill tool": a definition
    // builder answers an empty-named definition and the request drops it.
    const auto has = [](const std::vector<llm::ToolDefinition>& tools, const std::string& name) {
        return std::any_of(tools.begin(), tools.end(),
                           [&](const llm::ToolDefinition& t) { return t.name == name; });
    };
    Harness h;
    h.registry.Register(std::make_unique<testing::FakeTool>("probe"));
    h.registry.Register(std::make_unique<testing::FakeTool>("kept"));
    agent::AgentPreset preset;
    preset.tool_definition_overrides["probe"] = llm::ToolDefinition{};
    h.provider.PushResponse(TextResponse("hi"));
    h.Build(std::move(preset));

    h.loop->RunTurn(UserText("hi"));

    CHECK_FALSE(has(h.provider.requests().front().tools, "probe"));
    CHECK(has(h.provider.requests().front().tools, "kept"));
}

TEST_CASE("a preset-scoped definition follows its tool to an alias", "[agent_loop][preset]") {
    // Builders key the override by the DECLARED name; after ApplyAliases the
    // registry lists the tool under its surface name. The override must still
    // land, keeping the surface name the model calls.
    tools::ToolRegistry registry;
    registry.SetAttribution("node");
    registry.Register(std::make_unique<testing::FakeTool>("submit_result"));
    registry.Register(std::make_unique<testing::FakeTool>("report_failure"));
    registry.ClearAttribution();
    registry.SetAttribution("tasks");
    registry.Register(std::make_unique<testing::FakeTool>("wait_tasks"));
    registry.ClearAttribution();
    registry.ApplyAliases({{"node.submit_result", "done"}, {"node.report_failure", "fail"}});
    // As main's name resolution keys them: an alias answers to the declared name.
    registry.SetPermissionKeys({{"done", "submit_result"}, {"fail", "report_failure"}});

    agent::AgentPreset preset;
    preset.tools = {"submit_result", "report_failure", "wait_tasks"};
    llm::ToolDefinition scoped;
    scoped.name = "submit_result";
    scoped.description = "PRESET-SCOPED";
    scoped.input_schema = nlohmann::json{{"type", "object"}, {"required", {"answer"}}};
    preset.tool_definition_overrides["submit_result"] = scoped;
    preset.tool_definition_overrides["report_failure"] = llm::ToolDefinition{};  // withheld

    const auto offered = agent::OfferedToolDefinitions(preset, registry);
    REQUIRE(offered.size() == 2);
    const auto done = std::find_if(offered.begin(), offered.end(),
                                   [](const llm::ToolDefinition& d) { return d.name == "done"; });
    REQUIRE(done != offered.end());
    CHECK(done->description == "PRESET-SCOPED");
    CHECK(done->input_schema == scoped.input_schema);
    // Withheld under its alias too.
    for (const auto& def : offered) CHECK(def.name != "fail");
}

TEST_CASE("an aliased tool's sibling calls it by its alias, in the request and in its result",
          "[agent_loop][tool_references]") {
    // python_exec's text names its companion python_output; the operator
    // renamed the companion. What the model reads -- the request's tools
    // array and python_exec's own acknowledgment -- must name the alias.
    Harness h;
    auto exec = std::make_unique<testing::FakeTool>("python_exec",
                                                     "py-1 started; check {tool:python_output}.");
    exec->set_description("Run code. Companion: {tool:python_output}.");
    exec->set_resolve_references(true);
    h.registry.SetAttribution("tools-python");
    h.registry.Register(std::move(exec));
    h.registry.Register(std::make_unique<testing::FakeTool>("python_output"));
    h.registry.ClearAttribution();
    h.registry.ApplyAliases({{"tools-python.python_output", "py_out"}});
    h.provider.PushResponse(ToolUseResponse("tu1", "python_exec"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    h.loop->RunTurn(UserText("go"));

    const auto& tools = h.provider.requests().front().tools;
    const auto exec_def = std::find_if(tools.begin(), tools.end(), [](const auto& t) {
        return t.name == "python_exec";
    });
    REQUIRE(exec_def != tools.end());
    CHECK(exec_def->description == "Run code. Companion: py_out.");

    const llm::ToolResultBlock* block = nullptr;
    for (const auto& message : h.store.messages) {
        for (const auto& content : message.content) {
            if (const auto* result = std::get_if<llm::ToolResultBlock>(&content)) block = result;
        }
    }
    REQUIRE(block != nullptr);
    REQUIRE(block->content.size() == 1);
    CHECK(std::get<llm::TextBlock>(block->content.front()).text == "py-1 started; check py_out.");
}

TEST_CASE("OfferedToolDefinitions is exactly the preset's tools in the request",
          "[agent_loop]") {
    // ContextRequest::tool_keys is built from the same function, so what a
    // context contributor is told the session has must be what the model is
    // sent: no tool a builder withholds, none the session withholds.
    const auto names = [](const std::vector<llm::ToolDefinition>& tools) {
        std::vector<std::string> out;
        for (const auto& t : tools) out.push_back(t.name);
        std::sort(out.begin(), out.end());
        return out;
    };
    Harness h;
    h.AddTool("spawn_subagent");
    h.registry.Register(std::make_unique<testing::FakeTool>("probe"));
    h.registry.Register(std::make_unique<testing::FakeTool>("kept"));
    agent::AgentPreset preset;
    preset.tools = {"spawn_subagent", "probe", "kept"};
    preset.tool_definition_overrides["probe"] = llm::ToolDefinition{};
    const std::vector<std::string> withheld = {"spawn_subagent"};

    // The preset listing a withheld tool does not offer it.
    CHECK(names(agent::OfferedToolDefinitions(preset, h.registry, withheld)) ==
          std::vector<std::string>{"kept"});

    agent::LoopConfig config;
    config.withheld_tools = withheld;
    h.Build(preset, config);
    CHECK(names(h.loop->BuildChatRequest().tools) == std::vector<std::string>{"kept"});

    CHECK(names(agent::OfferedToolDefinitions(preset, h.registry)) ==
          std::vector<std::string>{"kept", "spawn_subagent"});
}

// --- Resume: seeded history ----------------------------------------------------

TEST_CASE("a seeded loop sends the stored history but never re-appends it",
          "[agent_loop][resume]") {
    // The resume invariant: the stored transcript becomes the working history,
    // and the store receives ONLY what the resumed session produces. Re-appending
    // the seed would duplicate every stored row.
    Harness h;
    std::vector<llm::Message> seeded = {
        UserText("first user message"),
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"first answer"}}},
        UserText("second user message"),
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"second answer"}}},
    };
    h.provider.PushResponse(TextResponse("third answer"));
    h.Build({}, {}, {}, agent::ResumeSeed{.history = seeded});

    const auto result = h.loop->RunTurn(UserText("third user message"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // The provider saw the whole resumed context, seed first.
    REQUIRE(h.provider.requests().size() == 1);
    const auto& sent = h.provider.requests().front().messages;
    REQUIRE(sent.size() == 5);
    CHECK(std::get<llm::TextBlock>(sent[0].content.front()).text == "first user message");
    CHECK(std::get<llm::TextBlock>(sent[3].content.front()).text == "second answer");
    CHECK(std::get<llm::TextBlock>(sent[4].content.front()).text == "third user message");
    // The store got exactly the new turn -- seed message, then the response.
    // This is the assertion that fails if the seed is appended instead of loaded.
    REQUIRE(h.store.messages.size() == 2);
    CHECK(std::get<llm::TextBlock>(h.store.messages[0].content.front()).text == "third user message");
    CHECK(std::get<llm::TextBlock>(h.store.messages[1].content.front()).text == "third answer");
    // Working history is seed + new turn.
    CHECK(h.loop->history().size() == 6);
}

TEST_CASE("a seeded history can trigger compaction before the first provider call",
          "[agent_loop][resume]") {
    // Without usage from a backend yet, the trigger works off the token
    // counter's figure for the loaded history. Without it, a resumed session
    // over the window would fail its first provider call outright.
    Harness h;
    std::vector<llm::Message> seeded = {
        UserText(std::string(400, 'x')),
        llm::Message{llm::Role::Assistant, {llm::TextBlock{std::string(400, 'y')}}},
        UserText(std::string(400, 'z')),
        llm::Message{llm::Role::Assistant, {llm::TextBlock{std::string(400, 'w')}}},
    };  // ~400 tokens at the estimate's 4 bytes a token > trigger

    int compactions = 0;
    auto compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                    const agent::CompactionRequest&) {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.provider.PushResponse(TextResponse("resumed"));
    // A fixed-token trigger: the strategy landed after this test was written,
    // and the point here is the SEEDED occupancy arming it, not which strategy.
    agent::LoopConfig config;
    config.auto_compact = true;
    config.compaction_trigger.kind = config::CompactionTriggerSettings::Kind::FixedTokens;
    config.compaction_trigger.tokens = 100;
    h.Build({}, config, compactor, agent::ResumeSeed{.history = std::move(seeded)});

    h.loop->RunTurn(UserText("continue"));

    CHECK(compactions == 1);
    // The summary replaced the older half BEFORE the call went out.
    REQUIRE(h.provider.requests().size() == 1);
    const auto& sent = h.provider.requests().front().messages;
    REQUIRE(sent.size() >= 1);
    CHECK(std::get<llm::TextBlock>(sent.front().content.front()).text == "[summary]");
}

// --- parallel dispatch ---------------------------------------------------------

// Every hold spins with a deadline rather than waiting on a barrier: a
// concurrency regression then fails the max-concurrency CHECK after the timeout
// instead of wedging the suite (the deadline.hpp rationale, inlined -- here the
// blocked side is a pool thread the loop itself joins, so a hard barrier could
// deadlock the very join under test).

// Rendezvous latch for the parallel tests: each arriving execution increments
// `arrivals` (never decremented -- `inside` is transient, so waiting on it
// races the first task's exit) and holds until the expected count is present
// or the deadline passes. A concurrency regression therefore degrades to a
// failed assertion after the timeout instead of a hung suite.
struct Rendezvous {
    std::atomic<int> arrivals{0};
    void Hold(int expected) {
        arrivals.fetch_add(1, std::memory_order_acq_rel);
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (arrivals.load(std::memory_order_acquire) < expected &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
    }
};

TEST_CASE("parallel-safe tools of one round execute concurrently", "[agent_loop][parallel]") {
    Harness h;
    auto counter = std::make_shared<ConcurrencyCounter>();
    auto gate = std::make_shared<Rendezvous>();
    auto hold = [gate] { gate->Hold(3); };
    h.AddProbe("pa", counter, hold);
    h.AddProbe("pb", counter, hold);
    h.AddProbe("pc", counter, hold);
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "pa"}, {"t2", "pb"}, {"t3", "pc"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.provider_calls == 2);
    // All three were inside execute() at once: the round ran in parallel.
    CHECK(counter->max.load() == 3);
}

TEST_CASE("tool results are appended in block order regardless of completion order",
          "[agent_loop][parallel]") {
    // The FIRST block is the slowest and the LAST the fastest, so executions
    // complete in exactly the reverse of block order -- and the persisted
    // results message must still read t1, t2, t3.
    Harness h2;
    auto slow = std::make_shared<ConcurrencyCounter>();
    auto mid = std::make_shared<ConcurrencyCounter>();
    auto fast = std::make_shared<ConcurrencyCounter>();
    auto sleep_hold = [](std::chrono::milliseconds how_long) {
        return [how_long] { std::this_thread::sleep_for(how_long); };
    };
    h2.AddProbe("slow", slow, sleep_hold(300ms));
    h2.AddProbe("mid", mid, sleep_hold(200ms));
    h2.AddProbe("fast", fast, sleep_hold(100ms));
    h2.provider.PushResponse(
        MultiToolUseResponse({{"t1", "slow"}, {"t2", "mid"}, {"t3", "fast"}}));
    h2.provider.PushResponse(TextResponse("done"));
    h2.Build();

    const auto result = h2.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(h2.store.messages.size() == 4);
    const auto& results_message = h2.store.messages[2];
    REQUIRE(results_message.content.size() == 3);
    CHECK(ResultOf(results_message, 0).tool_use_id == "t1");
    CHECK(ResultOf(results_message, 1).tool_use_id == "t2");
    CHECK(ResultOf(results_message, 2).tool_use_id == "t3");
    CHECK(std::get<llm::TextBlock>(ResultOf(results_message, 0).content.front()).text == "slow");
    CHECK(std::get<llm::TextBlock>(ResultOf(results_message, 2).content.front()).text == "fast");
    // Call order is the model's order, not completion order.
    REQUIRE(result.tool_names_invoked.size() == 3);
    CHECK(result.tool_names_invoked[0] == "slow");
    CHECK(result.tool_names_invoked[2] == "fast");
}

TEST_CASE("a serial-only tool never overlaps itself but runs beside parallel-safe calls",
          "[agent_loop][parallel]") {
    Harness h;
    auto serial_counter = std::make_shared<ConcurrencyCounter>();
    auto parallel_counter = std::make_shared<ConcurrencyCounter>();
    // The parallel pair rendezvous, so the serial executions genuinely overlap
    // the batch rather than racing to finish before it starts.
    auto gate = std::make_shared<Rendezvous>();
    auto parallel_hold = [gate] { gate->Hold(2); };
    auto& serial = h.AddProbe("serial", serial_counter, {});
    serial.parallel_safe_ = false;
    h.AddProbe("par1", parallel_counter, parallel_hold);
    h.AddProbe("par2", parallel_counter, parallel_hold);
    h.provider.PushResponse(MultiToolUseResponse(
        {{"t1", "serial"}, {"t2", "serial"}, {"t3", "par1"}, {"t4", "par2"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // The serial-only tool's two invocations never overlapped each other...
    CHECK(serial_counter->max.load() == 1);
    // ...while the parallel-safe pair ran together.
    CHECK(parallel_counter->max.load() == 2);
    // Every call still answered, in block order.
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 4);
    CHECK(ResultOf(results_message, 0).tool_use_id == "t1");
    CHECK_FALSE(ResultOf(results_message, 0).is_error);
    CHECK(ResultOf(results_message, 3).tool_use_id == "t4");
}

TEST_CASE("gating stays sequential in a parallel round: one ask, and the grant satisfies later calls",
          "[agent_loop][parallel][permissions]") {
    Harness h;
    h.checker_override = std::make_unique<GrantingPermissionChecker>();
    // No rule for the probe: it asks, so both calls need gating.
    h.executor_policy = tools::PermissionPolicy{};

    auto& tool = h.AddTool("gated");
    tool.set_disclosure(tools::PermissionDisclosure{
        "gated: /usr/bin/probe", {tools::GrantOffer{"k1", "allow /usr/bin/probe this session"}},
        true});

    h.provider.PushResponse(MultiToolUseResponse({{"t1", "gated"}, {"t2", "gated"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    auto* checker = static_cast<GrantingPermissionChecker*>(h.checker_override.get());
    // Gate-then-run: both decisions resolved sequentially BEFORE either
    // execution, so the grant the first call acquired satisfied the second.
    // Concurrent checks would have asked twice.
    REQUIRE(checker->seen.size() == 1);
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 2);
    CHECK_FALSE(ResultOf(results_message, 0).is_error);
    CHECK_FALSE(ResultOf(results_message, 1).is_error);
}

namespace {

// Answers in script order; the last answer repeats once the script runs out.
class ScriptedPermissionChecker : public tools::PermissionChecker {
public:
    explicit ScriptedPermissionChecker(std::vector<tools::PermissionResponse> script)
        : script_(std::move(script)) {}
    tools::PermissionResponse check(const tools::PermissionRequest&) override {
        const std::size_t index = std::min(asked, script_.size() - 1);
        ++asked;
        return script_[index];
    }
    std::size_t asked = 0;

private:
    std::vector<tools::PermissionResponse> script_;
};

std::string ResultText(const llm::Message& message, std::size_t index) {
    const auto& block = ResultOf(message, index);
    if (block.content.empty()) return {};
    return std::get<llm::TextBlock>(block.content.front()).text;
}

// A gated tool whose grant the scripted checker never takes, so every call of
// it prompts.
FakeTool& AddGatedTool(Harness& h) {
    h.executor_policy = tools::PermissionPolicy{};  // no rule: every call asks
    auto& tool = h.AddTool("gated");
    tool.set_disclosure(tools::PermissionDisclosure{
        "gated: /usr/bin/probe", {tools::GrantOffer{"k1", "allow /usr/bin/probe this session"}},
        true});
    return tool;
}

}  // namespace

TEST_CASE("deny and stop ends the turn: no call of the round runs, no provider call follows",
          "[agent_loop][permissions]") {
    Harness h;
    auto owned = std::make_unique<ScriptedPermissionChecker>(std::vector<tools::PermissionResponse>{
        {tools::PermissionDecision::Allow, {}},
        {tools::PermissionDecision::Deny, {}, {}, /*stop_turn=*/true}});
    auto* checker = owned.get();
    h.checker_override = std::move(owned);
    auto& tool = AddGatedTool(h);

    // No second response queued: a provider call after the stop would fail
    // the turn instead of ending it Cancelled.
    h.provider.PushResponse(
        MultiToolUseResponse({{"t1", "gated"}, {"t2", "gated"}, {"t3", "gated"}}));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    CHECK(result.provider_calls == 1);
    CHECK(checker->asked == 2);   // t3 is answered without a prompt
    CHECK(tool.calls.empty());    // t1 was allowed, but stop means stop
    REQUIRE(h.store.messages.size() == 3);
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 3);   // every tool_use answered
    for (std::size_t i = 0; i < 3; ++i) CHECK(ResultOf(results_message, i).is_error);
    CHECK(ResultText(results_message, 0).find("not run: the user stopped the turn") !=
          std::string::npos);
    CHECK(ResultText(results_message, 1).find("stopped the turn here") != std::string::npos);
    CHECK(ResultText(results_message, 2).find("not run: the user stopped the turn") !=
          std::string::npos);
}

TEST_CASE("deny and stop on the last round reports the stop, not the ceiling",
          "[agent_loop][permissions]") {
    Harness h;
    h.checker_override = std::make_unique<ScriptedPermissionChecker>(
        std::vector<tools::PermissionResponse>{
            {tools::PermissionDecision::Deny, {}, {}, /*stop_turn=*/true}});
    // It ends the turn, so the last round still gates it rather than
    // refusing it unrun.
    auto& tool = AddGatedTool(h);
    tool.set_turn_result(nlohmann::json(1));
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "gated"}}));
    h.Build({}, agent::LoopConfig{.max_turns = 1});

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    CHECK_FALSE(result.hit_max_turns);
    CHECK(h.provider.call_count() == 1);
    CHECK(tool.calls.empty());
}

TEST_CASE("deny with message hands the message to the model and the turn goes on",
          "[agent_loop][permissions]") {
    Harness h;
    h.checker_override = std::make_unique<ScriptedPermissionChecker>(
        std::vector<tools::PermissionResponse>{
            {tools::PermissionDecision::Deny, {}, "run the tests first", false}});
    auto& tool = AddGatedTool(h);

    h.provider.PushResponse(MultiToolUseResponse({{"t1", "gated"}}));
    h.provider.PushResponse(TextResponse("ok, running the tests"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.provider_calls == 2);
    CHECK(tool.calls.empty());
    const auto& results_message = h.store.messages[2];
    CHECK(ResultOf(results_message, 0).is_error);
    CHECK(ResultText(results_message, 0).find("run the tests first") != std::string::npos);
}

TEST_CASE("a cancel mid-round still answers every tool_use and reports Cancelled",
          "[agent_loop][parallel][cancel]") {
    Harness h;
    auto counter = std::make_shared<ConcurrencyCounter>();
    auto& pa = h.AddProbe("pa", counter, {});
    auto& pb = h.AddProbe("pb", counter, {});
    auto& pc = h.AddProbe("pc", counter, {});
    // The first execution to get in cancels the turn; every call must still be
    // answered -- one orphaned tool_use is a hard 400 on the next request.
    auto cancel_hold = [&h] {
        h.cancel_flag = true;
        std::this_thread::sleep_for(20ms);
    };
    pa.hold_ = cancel_hold;
    pb.hold_ = cancel_hold;
    pc.hold_ = cancel_hold;
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "pa"}, {"t2", "pb"}, {"t3", "pc"}}));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    REQUIRE(h.store.messages.size() == 3);
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 3);
    CHECK(ResultOf(results_message, 0).tool_use_id == "t1");
    CHECK(ResultOf(results_message, 1).tool_use_id == "t2");
    CHECK(ResultOf(results_message, 2).tool_use_id == "t3");
}

// Every assistant message carrying a tool_use block is answered by a following
// user message with a matching ToolResultBlock -- the property both wire
// formats hard-400 without. Run against any request's recorded messages.
void AssertAllToolUsesAnswered(std::span<const llm::Message> messages,
                               const std::string& context) {
    for (std::size_t i = 0; i < messages.size(); ++i) {
        if (messages[i].role != llm::Role::Assistant) continue;
        for (const auto& block : messages[i].content) {
            const auto* use = std::get_if<llm::ToolUseBlock>(&block);
            if (use == nullptr) continue;
            bool answered = false;
            for (std::size_t j = i + 1; j < messages.size() && !answered; ++j) {
                if (messages[j].role != llm::Role::User) continue;
                for (const auto& result_block : messages[j].content) {
                    if (const auto* result = std::get_if<llm::ToolResultBlock>(&result_block)) {
                        if (result->tool_use_id == use->id) answered = true;
                    }
                }
            }
            INFO(context << ": tool_use " << use->id << " (message " << i << ")");
            CHECK(answered);
        }
    }
}

TEST_CASE("a cancel landing after tool blocks streamed still yields a provider-valid "
          "transcript",
          "[agent_loop][invariant][cancel]") {
    // A response that carries COMPLETE tool_use blocks but stops on Cancelled
    // -- the sink aborting after the model finished streaming its calls, the
    // most natural cancel moment -- must not leave an orphaned tool_use (a hard
    // 400 on EVERY later turn). Calls that never ran are dropped from the
    // stored message; the turn ends and the next request serializes.
    Harness h;
    h.AddTool("probe");
    h.Build();

    h.provider.PushResponse(MultiToolUseResponse({{"u1", "probe"}}));
    llm::ChatResponse cancelled_with_tools;
    cancelled_with_tools.content.push_back(
        llm::ToolUseBlock{"u2", "probe", nlohmann::json::object()});
    cancelled_with_tools.stop_reason = llm::StopReason::Cancelled;
    cancelled_with_tools.usage.input_tokens = 10;
    cancelled_with_tools.usage.output_tokens = 5;
    h.provider.PushResponse(std::move(cancelled_with_tools));
    h.provider.PushResponse(TextResponse("after the cancel"));

    const auto first = h.loop->RunTurn(UserText("go"));
    CHECK(first.stop_reason == llm::StopReason::Cancelled);

    // THE 400 REGRESSION: the next turn's request must serialize. Every
    // tool_use -- including u2 from the cancelled round -- is answered.
    const auto second = h.loop->RunTurn(UserText("continue"));
    CHECK(second.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(h.provider.requests().size() == 3);
    AssertAllToolUsesAnswered(h.provider.requests()[2].messages, "post-cancel request");

    // u2 never ran, so nothing of it is stored -- no tool_use, no result.
    for (const auto& message : h.store.messages) {
        for (const auto& block : message.content) {
            if (const auto* use = std::get_if<llm::ToolUseBlock>(&block)) {
                CHECK(use->id != "u2");
            }
            if (const auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
                CHECK(result->tool_use_id != "u2");
            }
        }
    }
}

TEST_CASE("a max_tokens cut with complete tool calls repairs the same way",
          "[agent_loop][invariant]") {
    // The other break path: MaxTokens is reported as itself and ends the turn,
    // and a cut that arrived after complete tool_calls used to orphan them
    // exactly as a cancel did.
    Harness h;
    h.AddTool("probe");
    h.Build();

    h.provider.PushResponse(MultiToolUseResponse({{"u1", "probe"}}));
    llm::ChatResponse truncated_with_tools;
    truncated_with_tools.content.push_back(
        llm::ToolUseBlock{"u2", "probe", nlohmann::json::object()});
    truncated_with_tools.stop_reason = llm::StopReason::MaxTokens;
    truncated_with_tools.usage.input_tokens = 10;
    truncated_with_tools.usage.output_tokens = 5;
    h.provider.PushResponse(std::move(truncated_with_tools));
    h.provider.PushResponse(TextResponse("after the cut"));

    const auto first = h.loop->RunTurn(UserText("go"));
    CHECK(first.stop_reason == llm::StopReason::MaxTokens);

    const auto second = h.loop->RunTurn(UserText("continue"));
    CHECK(second.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(h.provider.requests().size() == 3);
    AssertAllToolUsesAnswered(h.provider.requests()[2].messages, "post-max-tokens request");
}

namespace {

// What a provider hands back for a call whose arguments did not parse.
llm::ToolUseBlock MalformedUse(std::string id, std::string name) {
    llm::ToolUseBlock use{std::move(id), std::move(name), nlohmann::json::object()};
    use.malformed_input = "parsing stopped at byte 40 of 40 received: unexpected end of input";
    return use;
}

std::string TextOfResult(const llm::ToolResultBlock& result) {
    std::string text;
    for (const auto& block : result.content) text += std::get<llm::TextBlock>(block).text;
    return text;
}

}  // namespace

TEST_CASE("a call whose arguments did not parse is answered with an error, never run",
          "[agent_loop][malformed_tool_call]") {
    // A malformed call used to fail the whole response as a ParseError --
    // the round's other calls and its text lost, and no retry fixed it.
    Harness h;
    FakeTool& write = h.AddTool("write");
    FakeTool& read = h.AddTool("read");
    h.Build();

    llm::ChatResponse round;
    round.content.push_back(llm::TextBlock{"writing it now"});
    round.content.push_back(llm::ToolUseBlock{"u1", "read", {{"path", "a"}}});
    round.content.push_back(MalformedUse("u2", "write"));
    round.stop_reason = llm::StopReason::ToolUse;
    h.provider.PushResponse(std::move(round));
    h.provider.PushResponse(TextResponse("resent"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(write.calls.empty());
    CHECK(read.calls.size() == 1);
    REQUIRE(h.store.messages.size() == 4);
    const auto& answer = ResultOf(h.store.messages[2], 1);
    CHECK(answer.tool_use_id == "u2");
    CHECK(answer.is_error);
    const std::string text = TextOfResult(answer);
    CHECK(text.find("`write` was not run") != std::string::npos);
    CHECK(text.find("not valid JSON") != std::string::npos);
    CHECK(text.find("byte 40 of 40") != std::string::npos);
    CHECK(text.find("output token limit") == std::string::npos);
    // The call stays in the history with an empty object: it replays on
    // both wire formats.
    const auto& stored_use = std::get<llm::ToolUseBlock>(h.store.messages[1].content[2]);
    CHECK(stored_use.input == nlohmann::json::object());
    // A client that saw the call start sees it finish, as an error.
    std::lock_guard lock(h.sink_mu);
    int started = 0, finished_with_error = 0;
    for (const auto& event : h.lifecycle_events) {
        if (event.tool_use_id != "u2") continue;
        if (event.started) ++started;
        if (!event.started && event.is_error) ++finished_with_error;
    }
    CHECK(started == 1);
    CHECK(finished_with_error == 1);
}

TEST_CASE("a call the output limit cut off is answered, and the turn goes on",
          "[agent_loop][malformed_tool_call]") {
    // Before, a max_tokens response's calls were dropped and the turn ended
    // MaxTokens: the model never learned why its call vanished.
    Harness h;
    FakeTool& write = h.AddTool("write");
    h.Build();

    llm::ChatResponse cut;
    cut.content.push_back(MalformedUse("u1", "write"));
    cut.stop_reason = llm::StopReason::MaxTokens;
    h.provider.PushResponse(std::move(cut));
    h.provider.PushResponse(TextResponse("split it up"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(write.calls.empty());
    REQUIRE(h.provider.requests().size() == 2);
    AssertAllToolUsesAnswered(h.provider.requests()[1].messages, "after the cut call");
    const auto& answer = ResultOf(h.store.messages[2], 0);
    CHECK(answer.is_error);
    const std::string text = TextOfResult(answer);
    CHECK(text.find("`write` was not run") != std::string::npos);
    CHECK(text.find("output token limit") != std::string::npos);
    CHECK(text.find("smaller arguments") != std::string::npos);
}

namespace {

// What every provider now hands back for arguments past the depth limit
// (llm::ParseToolArguments, which both providers' paths share).
llm::ToolUseBlock TooDeepUse(std::string id, std::string name) {
    llm::ToolUseBlock use{std::move(id), std::move(name), nlohmann::json::object()};
    llm::ParseToolArguments(use, std::string(llm::kMaxJsonDepth + 1, '['));
    return use;
}

}  // namespace

TEST_CASE("a call whose arguments nest past the depth limit is answered, and the turn goes on",
          "[agent_loop][malformed_tool_call]") {
    // The depth guard ran before the marked-call path and threw a ParseError:
    // the whole turn failed, and no retry could fix it.
    Harness h;
    FakeTool& write = h.AddTool("write");
    FakeTool& read = h.AddTool("read");
    h.Build();

    llm::ChatResponse round;
    round.content.push_back(llm::ToolUseBlock{"u1", "read", {{"path", "a"}}});
    round.content.push_back(TooDeepUse("u2", "write"));
    round.stop_reason = llm::StopReason::ToolUse;
    h.provider.PushResponse(std::move(round));
    h.provider.PushResponse(TextResponse("flattened"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(write.calls.empty());
    CHECK(read.calls.size() == 1);
    REQUIRE(h.provider.requests().size() == 2);
    AssertAllToolUsesAnswered(h.provider.requests()[1].messages, "after the too-deep call");
    const auto& answer = ResultOf(h.store.messages[2], 1);
    CHECK(answer.tool_use_id == "u2");
    CHECK(answer.is_error);
    const std::string text = TextOfResult(answer);
    CHECK(text.find("`write` was not run") != std::string::npos);
    CHECK(text.find("nest too deeply") != std::string::npos);
    CHECK(text.find("the limit is " + std::to_string(llm::kMaxJsonDepth)) != std::string::npos);
    CHECK(text.find("flatter arguments") != std::string::npos);
    CHECK(text.find("not valid JSON") == std::string::npos);
}

TEST_CASE("a too-deep call on an output-limit stop is not blamed on the limit",
          "[agent_loop][malformed_tool_call]") {
    // Refused whole rather than cut: "the output limit cut the call off"
    // would send the model splitting content that was never the problem.
    Harness h;
    h.AddTool("write");
    h.Build();

    llm::ChatResponse response;
    response.content.push_back(TooDeepUse("u1", "write"));
    response.stop_reason = llm::StopReason::MaxTokens;
    h.provider.PushResponse(std::move(response));
    h.provider.PushResponse(TextResponse("flattened"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    const std::string text = TextOfResult(ResultOf(h.store.messages[2], 0));
    CHECK(text.find("flatter arguments") != std::string::npos);
    CHECK(text.find("output token limit") == std::string::npos);
}

TEST_CASE("a too-deep call is answered before the permission gate, beside a deny-and-stop",
          "[agent_loop][malformed_tool_call][permissions]") {
    // Every call of the gated tool asks: a too-deep call that reached the
    // gate would raise a prompt for arguments nobody could read. One after
    // the stop is answered as stopped, like any call there.
    Harness h;
    auto owned = std::make_unique<ScriptedPermissionChecker>(std::vector<tools::PermissionResponse>{
        {tools::PermissionDecision::Deny, {}, {}, /*stop_turn=*/true}});
    auto* checker = owned.get();
    h.checker_override = std::move(owned);
    auto& tool = AddGatedTool(h);
    llm::ChatResponse round;
    round.content.push_back(TooDeepUse("u1", "gated"));
    round.content.push_back(llm::ToolUseBlock{"u2", "gated", nlohmann::json::object()});
    round.content.push_back(TooDeepUse("u3", "gated"));
    round.stop_reason = llm::StopReason::ToolUse;
    h.provider.PushResponse(std::move(round));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    CHECK(checker->asked == 1);   // u2 alone
    CHECK(tool.calls.empty());
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 3);
    CHECK(ResultText(results_message, 0).find("nest too deeply") != std::string::npos);
    CHECK(ResultText(results_message, 2).find("not run: the user stopped the turn") !=
          std::string::npos);
}

TEST_CASE("a call a provider flagged too deep without a reason is still answered, not run",
          "[agent_loop][malformed_tool_call]") {
    // A provider may fill the block by hand: the flag alone must gate it.
    Harness h;
    FakeTool& write = h.AddTool("write");
    h.Build();
    llm::ToolUseBlock use{"u1", "write", nlohmann::json::object()};
    use.input_too_deep = true;
    llm::ChatResponse round;
    round.content.push_back(std::move(use));
    round.stop_reason = llm::StopReason::ToolUse;
    h.provider.PushResponse(std::move(round));
    h.provider.PushResponse(TextResponse("flattened"));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(write.calls.empty());
    const auto& answer = ResultOf(h.store.messages[2], 0);
    CHECK(answer.is_error);
    CHECK(TextOfResult(answer) ==
          "The call to `write` was not run: its arguments nest too deeply. Send the call again "
          "with flatter arguments: fewer levels of nested objects and arrays.");
}

TEST_CASE("a throwing lifecycle sink costs the event, never the tool result",
          "[agent_loop][invariant]") {
    // execute_one's sink calls are the one seam on the §12.2 path that ran
    // unguarded -- and on a pool thread an escape is std::terminate for the
    // whole process, while an unwind on the worker would race the round's
    // other submitted tasks against this stack frame. The sinks are contained;
    // the transcript is the authoritative record.
    Harness h;
    h.AddTool("probe");
    h.throwing_lifecycle_sink = true;
    h.Build();

    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.provider.PushResponse(TextResponse("done"));

    const auto result = h.loop->RunTurn(UserText("go"));
    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    // Four rows: seed, assistant(tool_use), results, and the turn's own
    // continuation -- the round ended, the loop called again, "done" ended it.
    REQUIRE(h.store.messages.size() == 4);
    REQUIRE(h.store.messages[2].content.size() == 1);
    CHECK_FALSE(ResultOf(h.store.messages[2], 0).is_error);
}

TEST_CASE("max_parallel_tool_calls = 1 reproduces sequential dispatch",
          "[agent_loop][parallel]") {
    Harness h;
    auto counter = std::make_shared<ConcurrencyCounter>();
    auto hold = [] { std::this_thread::sleep_for(20ms); };
    h.AddProbe("pa", counter, hold);
    h.AddProbe("pb", counter, hold);
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "pa"}, {"t2", "pb"}}));
    h.provider.PushResponse(TextResponse("done"));
    agent::LoopConfig config;
    config.max_parallel_tool_calls = 1;
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(counter->max.load() == 1);
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 2);
    CHECK(ResultOf(results_message, 0).tool_use_id == "t1");
}

TEST_CASE("an unknown tool in a parallel round is answered, not fatal",
          "[agent_loop][parallel]") {
    Harness h;
    h.AddProbe("real", std::make_shared<ConcurrencyCounter>(), {});
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "nope"}, {"t2", "real"}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    const auto& results_message = h.store.messages[2];
    REQUIRE(results_message.content.size() == 2);
    CHECK(ResultOf(results_message, 0).tool_use_id == "t1");
    CHECK(ResultOf(results_message, 0).is_error);
    CHECK_FALSE(ResultOf(results_message, 1).is_error);
}

TEST_CASE("pre_compact and post_compact hook points fire on both the auto trigger and /compact",
          "[agent_loop][compaction][hooks]") {
    // Track O: the compaction pair is emitted from the shared Compact() body,
    // so both the occupancy trigger and the manual /compact path reach it. The
    // actions log to a file, which keeps the assertion on the DISPATCH ORDER
    // (pre before post, both present) rather than on a mocked seam.
    testing::TempDir arena;
    const auto log = arena.path() / "compaction.log";
    const auto make_action = [&](const std::string& point) {
        minimal::config::HookActionConfig action;
        action.on = point;
        action.command = "echo " + point + " >> '" + log.string() + "'";
        return action;
    };
    minimal::config::HooksConfig hooks_config;
    hooks_config.hooks.push_back(make_action(minimal::hooks::kPreCompact));
    hooks_config.hooks.push_back(make_action(minimal::hooks::kPostCompact));
    hooks::HookDispatcher dispatcher{common::DefaultLogger()};
    (void)dispatcher.Configure(hooks_config);

    Harness h;
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));

    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    // TextResponse reports 10 in + 5 out = occupancy 15, over a fixed trigger
    // of 10: the second turn's trigger fires the AUTO path.
    agent::LoopConfig config{.auto_compact = true, .compaction_trigger = FixedTrigger(10)};
    config.hooks = &dispatcher;
    h.Build({}, config, compactor);

    h.loop->RunTurn(UserText("a"));  // occupancy 15 < trigger evaluated... first turn: no compaction
    h.loop->RunTurn(UserText("b"));  // crosses the trigger: auto compaction

    const auto read_lines = [&log] {
        std::ifstream in(log);
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);) lines.push_back(line);
        return lines;
    };

    // The pair is observe-only, i.e. EmitAsync: drain the dispatch thread
    // before asserting on its side effects.
    dispatcher.WaitForIdleForTesting();
    REQUIRE(std::filesystem::exists(log));
    REQUIRE(read_lines().size() == 2);

    // The manual path (/compact -> CompactNow) fires the same pair, with the
    // same points; per-turn cooldown does not block a manual call.
    h.loop->CompactNow();
    dispatcher.WaitForIdleForTesting();
    const auto lines = read_lines();
    REQUIRE(lines.size() == 4);
    CHECK(lines[0] == "core.pre_compact");
    CHECK(lines[1] == "core.post_compact");
    CHECK(lines[2] == "core.pre_compact");
    CHECK(lines[3] == "core.post_compact");
}

TEST_CASE("the retry wait honors the server's Retry-After hint", "[agent_loop][retry]") {
    // The hint was parsed, carried, and tested end to end -- and then ignored
    // by the only consumer there ever was: retrying a 429 sooner than its
    // Retry-After converts one rate-limit event into max_retries more. With a
    // computed backoff far below the hint, the wait is the hint's floor (the
    // equal-jitter floor pattern: the assertion needs a lower bound that
    // exists, so the hint, not the jitter, sets it).
    Harness h;
    agent::LoopConfig config;
    config.max_retries = 1;
    config.retry_base_delay = std::chrono::milliseconds{50};
    config.retry_max_delay = std::chrono::milliseconds{100};
    h.Build({}, config);

    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RateLimit, "429", 429,
                                       std::chrono::milliseconds{400}));
    h.provider.PushResponse(TextResponse("recovered"));

    const auto started = std::chrono::steady_clock::now();
    const auto result = h.loop->RunTurn(UserText("go"));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    INFO("retry waited " << elapsed << " ms; the hint alone is 400");
    CHECK(elapsed >= 380);  // the hint, minus a small scheduling allowance
    CHECK(elapsed < 5000);  // and not the ceiling of a misapplied hint
}

// ---------------------------------------------------------------------------
// S4: the compaction strategy seam
// ---------------------------------------------------------------------------

TEST_CASE("LoopConfig.cut_selector is consulted instead of the default summarize cut",
         "[agent_loop][compaction]") {
    Harness h;
    std::size_t seen_size = 0;
    auto compactor = [&seen_size](std::span<const llm::Message> messages_to_compact,
                                  llm::LlmProvider&,
                                  const agent::CompactionRequest&) -> std::optional<agent::CompactionResult> {
        seen_size = messages_to_compact.size();
        return agent::CompactionResult{UserText("[summary]"), 0};
    };

    agent::LoopConfig config;
    // A cut_selector that always proposes 1, regardless of history size --
    // the opposite of history.size()/2, so the test fails if Compact() ever
    // falls back to the legacy default while a selector is set.
    h.UseCut(config, [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) {
        return std::size_t{1};
    });
    h.Build({}, config, compactor,
            agent::ResumeSeed{.history = {UserText("a"), UserText("b"), UserText("c"),
                                          UserText("d")}});

    const auto cut = h.loop->CompactNow();
    REQUIRE(cut.has_value());
    CHECK(*cut == 1);
    // The summarizer reads the whole working history; the cut only decides how
    // much of it the summary replaces.
    CHECK(seen_size == 4);
    REQUIRE(h.loop->history().size() == 4);  // [summary, b, c, d]
}

TEST_CASE("a proposed cut is still snapped to a safe tool-call boundary, never trusted "
         "verbatim",
         "[agent_loop][compaction]") {
    // The seam's core invariant: a strategy's cut is a starting point, never
    // a guarantee. A selector proposing 1 here would put ONLY message[0]'s
    // tool_use in the compacted region, excluding message[1] -- its own
    // result -- from it: an orphaned call. snap_compaction_boundary must
    // pull the boundary back to 0, which agent_loop then treats as "no safe
    // boundary" (elision has nothing worth shrinking here -- the result is
    // two bytes -- so it falls through to the genuine last-resort warning).
    Harness h;
    bool summarizer_called = false;
    auto compactor = [&summarizer_called](std::span<const llm::Message>, llm::LlmProvider&,
                                          const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        summarizer_called = true;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };

    llm::ToolUseBlock use;
    use.id = "call_1";
    use.name = "read";
    use.input = nlohmann::json::object();
    llm::ToolResultBlock result;
    result.tool_use_id = "call_1";
    result.content = {llm::TextBlock{"ok"}};

    agent::LoopConfig config;
    h.UseCut(config, [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) {
        return std::size_t{1};  // between the tool_use and its own result -- unsafe
    });
    h.Build({}, config, compactor,
            agent::ResumeSeed{.history = {llm::Message{llm::Role::Assistant, {use}},
                                          llm::Message{llm::Role::User, {result}}, UserText("c"),
                                          UserText("d")}});

    const auto cut = h.loop->CompactNow();
    CHECK_FALSE(cut.has_value());
    CHECK_FALSE(summarizer_called);
}

TEST_CASE("a cut_selector declining to cut (candidate 0) is 'nothing to compact', not "
         "'no safe boundary'",
         "[agent_loop][compaction][invariant]") {
    // THE BUG: compaction_keep_recent_tokens set at or above the resolved
    // trigger makes the real cut_selector (ProposeSummarizeCut) return 0
    // directly -- its own token-budget walk covers the whole working set --
    // BEFORE the boundary snap ever runs. That used to fall into the SAME
    // branch as "snap shrank a nonzero candidate to 0 because there is no
    // safe tool-call boundary", which elides the largest tool result in
    // place: a misconfiguration with nothing to do with message pairing
    // silently truncated a tool result every turn the trigger stayed armed.
    Harness h;
    bool summarizer_called = false;
    auto compactor = [&summarizer_called](std::span<const llm::Message>, llm::LlmProvider&,
                                          const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        summarizer_called = true;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };

    // A large tool result -- big enough that, if elision ran, it would be
    // visibly truncated (kElisionMinSizeToBother is 1000 bytes; this clears
    // it comfortably). Its survival intact is what proves elision did NOT
    // run.
    llm::ToolResultBlock result;
    result.tool_use_id = "call_1";
    result.content = {llm::TextBlock{std::string(5000, 'x')}};
    const llm::Message result_message{llm::Role::User, {result}};

    agent::LoopConfig config;
    // The exact shape ProposeSummarizeCut takes when keep_recent_tokens
    // covers everything: 0, unconditionally, before any boundary reasoning.
    h.UseCut(config, [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) {
        return std::size_t{0};
    });
    h.Build({}, config, compactor,
            agent::ResumeSeed{.history = {UserText("a"), result_message, UserText("c")}});

    const auto cut = h.loop->CompactNow();
    CHECK_FALSE(cut.has_value());
    CHECK_FALSE(summarizer_called);

    // The tool result is byte-for-byte untouched -- elision never ran.
    const auto& history = h.loop->history();
    REQUIRE(history.size() == 3);
    const auto& surviving = std::get<llm::ToolResultBlock>(history[1].content[0]);
    REQUIRE(surviving.content.size() == 1);
    const auto& text = std::get<llm::TextBlock>(surviving.content[0]);
    CHECK(text.text == std::string(5000, 'x'));
}

TEST_CASE("a preset's compaction strategy cuts where it summarizes",
          "[agent_loop][compaction]") {
    // THE BUG: the summarizer came from the preset's compaction_strategy,
    // but the cut always from the settings-level strategy -- a preset-only
    // plugin strategy never had its cut used.
    agent::CompactionStrategyRegistry strategies;
    std::size_t preset_cut_calls = 0;
    agent::CompactionStrategy preset_strategy;
    preset_strategy.cut_selector = [&preset_cut_calls](const std::vector<llm::Message>&,
                                                       std::int64_t, const agent::MessageTokenCount&) {
        ++preset_cut_calls;
        return std::size_t{2};
    };
    bool preset_summarized = false;
    preset_strategy.summarize = [&preset_summarized](std::span<const llm::Message>,
                                                     llm::LlmProvider&,
                                                     const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        preset_summarized = true;
        return agent::CompactionResult{UserText("[preset summary]"), 0};
    };
    REQUIRE(strategies.Register("preset-only", preset_strategy));

    Harness h;
    h.compaction_strategies = &strategies;
    agent::LoopConfig config;
    std::size_t settings_cut_calls = 0;
    agent::CompactionStrategy settings_strategy;
    settings_strategy.cut_selector = [&settings_cut_calls](const std::vector<llm::Message>&,
                                                           std::int64_t,
                             const agent::MessageTokenCount&) {
        ++settings_cut_calls;
        return std::size_t{1};
    };
    settings_strategy.summarize = agent::compact_messages;
    REQUIRE(strategies.Register("settings-level", settings_strategy));
    config.compaction_strategy = "settings-level";
    agent::AgentPreset preset;
    preset.compaction_strategy = "preset-only";
    h.Build(preset, config, {},
            agent::ResumeSeed{.history = {UserText("a"), UserText("b"), UserText("c"),
                                          UserText("d")}});

    REQUIRE(h.loop->CompactNow().has_value());
    CHECK(preset_cut_calls == 1);
    CHECK(settings_cut_calls == 0);
    CHECK(preset_summarized);
}

TEST_CASE("a throwing cut selector still emits post_compact", "[agent_loop][compaction][hooks]") {
    // ChooseCut promises every nullopt exit emitted post_compact; the throw
    // path returned without it, so a hook consumer missed the failure.
    testing::TempDir arena;
    const auto log = arena.path() / "post_compact.json";
    minimal::config::HookActionConfig action;
    action.on = minimal::hooks::kPostCompact;
    action.command = "cat > '" + log.string() + "'";
    minimal::config::HooksConfig hooks_config;
    hooks_config.hooks.push_back(action);
    hooks::HookDispatcher dispatcher{common::DefaultLogger()};
    (void)dispatcher.Configure(hooks_config);

    Harness h;
    agent::LoopConfig config;
    config.hooks = &dispatcher;
    h.UseCut(config, [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) -> std::size_t {
        throw std::runtime_error("selector bug");
    });
    h.Build({}, config, {},
            agent::ResumeSeed{.history = {UserText("a"), UserText("b"), UserText("c")}});

    CHECK_FALSE(h.loop->CompactNow().has_value());
    dispatcher.WaitForIdleForTesting();
    std::ifstream in(log);
    REQUIRE(in.good());
    const auto payload = nlohmann::json::parse(in);
    CHECK(payload.at("trigger") == "manual");
    CHECK(payload.at("error") == "compaction cut selector threw");
}

TEST_CASE("no safe compaction boundary elides the largest tool result instead of accepting "
         "unbounded growth",
         "[agent_loop][compaction]") {
    // A 2-message history where message[0]'s tool_use has NO matching result
    // anywhere in the history -- every candidate cut lands inside it, so
    // snap_compaction_boundary always returns 0 (compaction_boundary.cpp).
    Harness h;
    bool summarizer_called = false;
    auto compactor = [&summarizer_called](std::span<const llm::Message>, llm::LlmProvider&,
                                          const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        summarizer_called = true;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };

    llm::ToolUseBlock use;
    use.id = "call_1";
    use.name = "read";
    use.input = nlohmann::json::object();

    llm::ToolResultBlock huge;
    huge.tool_use_id = "unrelated";  // orphans call_1 regardless -- never answers it
    huge.content = {llm::TextBlock{std::string(5000, 'x')}};

    h.Build({}, {}, compactor,
            agent::ResumeSeed{.history = {llm::Message{llm::Role::Assistant, {use}},
                                          llm::Message{llm::Role::User, {huge}}}});

    const auto cut = h.loop->CompactNow();
    CHECK_FALSE(cut.has_value());     // nothing was folded into a summary
    CHECK_FALSE(summarizer_called);   // the elision path never reaches the summarizer

    REQUIRE(h.loop->history().size() == 2);
    const auto& shrunk = std::get<llm::ToolResultBlock>(h.loop->history()[1].content.at(0));
    const auto& text = std::get<llm::TextBlock>(shrunk.content.at(0)).text;
    CHECK(text.size() < 5000);
    CHECK(text.find("omitted") != std::string::npos);
}

TEST_CASE("no safe boundary AND nothing worth eliding falls back to the genuine last resort",
         "[agent_loop][compaction]") {
    // Same orphaned-tool_use shape, but every tool result is already small --
    // ElideLargestToolResult must decline (nothing large enough to bother
    // with), leaving history untouched.
    Harness h;
    llm::ToolUseBlock use;
    use.id = "call_1";
    use.name = "read";
    use.input = nlohmann::json::object();
    llm::ToolResultBlock small;
    small.tool_use_id = "unrelated";
    small.content = {llm::TextBlock{"tiny"}};

    bool summarizer_called = false;
    auto compactor = [&summarizer_called](std::span<const llm::Message>, llm::LlmProvider&,
                                          const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        summarizer_called = true;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.Build({}, {}, compactor,
            agent::ResumeSeed{.history = {llm::Message{llm::Role::Assistant, {use}},
                                          llm::Message{llm::Role::User, {small}}}});

    const auto cut = h.loop->CompactNow();
    CHECK_FALSE(cut.has_value());
    CHECK_FALSE(summarizer_called);
    REQUIRE(h.loop->history().size() == 2);
    const auto& unchanged = std::get<llm::ToolResultBlock>(h.loop->history()[1].content.at(0));
    CHECK(std::get<llm::TextBlock>(unchanged.content.at(0)).text == "tiny");
}

// --- preset state delivery ---------------------------------------------------

// Records what ctx.preset_state pointed at during execute() AND during
// Disclose() (the Ask gate), copying the state (the tests bind a json) --
// the pointer itself is per-invocation and gone by the time the test reads.
// Disclose sees it too: disclosure and grant keys are computed from it
// inside Prepare. Also records whether the whole map came along, for a
// contract another plugin answers.
class OptionsProbeTool : public tools::Tool {
public:
    explicit OptionsProbeTool(std::string name) : name_(std::move(name)) {
        spec_.name = name_;
        spec_.definition.name = name_;
        spec_.definition.description = "options probe";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        seen.push_back(StateOf(ctx.preset_state));
        others.push_back(ctx.preset_states != nullptr
                             ? StateOf(config::PresetStateOf(*ctx.preset_states, "other"))
                             : nlohmann::json());
        return {false, name_};
    }

    tools::PermissionDisclosure Disclose(const nlohmann::json&,
                                         const tools::ToolContext& ctx) const override {
        disclosed.push_back(StateOf(ctx.preset_state));
        tools::PermissionDisclosure disclosure;
        disclosure.summary = name_;
        disclosure.complete = true;
        return disclosure;
    }

    std::vector<nlohmann::json> seen;
    std::vector<nlohmann::json> others;  // what "other" bound, through the map
    mutable std::vector<nlohmann::json> disclosed;

private:
    static nlohmann::json StateOf(const void* state) {
        return state != nullptr ? *static_cast<const nlohmann::json*>(state) : nlohmann::json();
    }

    tools::ToolSpec spec_;
    std::string name_;
};

// A preset whose states hold one for `plugin` (a json, as a test binder
// would make), and one other plugin's.
agent::AgentPreset PresetWithState(const std::string& plugin, nlohmann::json state) {
    agent::AgentPreset preset;
    preset.plugin_states[plugin] = std::make_shared<const nlohmann::json>(std::move(state));
    preset.plugin_states["other"] = std::make_shared<const nlohmann::json>(nlohmann::json{{"key", 1}});
    return preset;
}

OptionsProbeTool& AddProbeOf(Harness& h, const std::string& plugin, const std::string& name) {
    auto owned = std::make_unique<OptionsProbeTool>(name);
    OptionsProbeTool& probe = *owned;
    h.registry.SetAttribution(plugin);
    h.registry.Register(std::move(owned));
    h.registry.ClearAttribution();
    return probe;
}

TEST_CASE("a tool receives its own plugin's state from the active preset",
          "[agent_loop][options]") {
    Harness h;
    auto& probe = AddProbeOf(h, "tools-python", "probe");

    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build(PresetWithState("tools-python", {{"packages", {"numpy"}}}));

    h.loop->RunTurn(UserText("go"));

    // Exactly its OWN plugin's state -- not another plugin's -- and the
    // whole map beside it, to hand to another plugin's contract.
    REQUIRE(probe.seen.size() == 1);
    CHECK(probe.seen[0] == nlohmann::json{{"packages", {"numpy"}}});
    REQUIRE(probe.others.size() == 1);
    CHECK(probe.others[0] == nlohmann::json{{"key", 1}});
}

TEST_CASE("Disclose sees the same state execute does", "[agent_loop][options]") {
    Harness h;
    h.checker_override = std::make_unique<GrantingPermissionChecker>();
    // No rule for the probe: it asks, so the gate calls Disclose inside Prepare.
    h.executor_policy = tools::PermissionPolicy{};
    auto& probe = AddProbeOf(h, "tools-python", "probe");

    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build(PresetWithState("tools-python", {{"packages", {"numpy"}}}));

    h.loop->RunTurn(UserText("go"));

    REQUIRE(probe.disclosed.size() == 1);
    REQUIRE(probe.seen.size() == 1);
    CHECK(probe.disclosed[0] == probe.seen[0]);
    CHECK(probe.disclosed[0] == nlohmann::json{{"packages", {"numpy"}}});
}

TEST_CASE("an aliased tool receives its registering plugin's state",
          "[agent_loop][options]") {
    // The surface name is the alias; the owner is still the plugin that
    // registered the tool under its declared name.
    Harness h;
    auto& probe = AddProbeOf(h, "tools-python", "probe");
    h.registry.ApplyAliases({{"tools-python.probe", "py_probe"}});
    // As main's name resolution keys it: the alias answers to the declared name.
    h.registry.SetPermissionKeys({{"py_probe", "probe"}});
    REQUIRE(h.registry.OriginalNameFor("py_probe") == "probe");

    h.provider.PushResponse(ToolUseResponse("tu1", "py_probe"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build(PresetWithState("tools-python", {{"packages", {"numpy"}}}));

    h.loop->RunTurn(UserText("go"));

    REQUIRE(probe.seen.size() == 1);
    CHECK(probe.seen[0] == nlohmann::json{{"packages", {"numpy"}}});
}

TEST_CASE("a tool-source group tool receives the state of the plugin owning its namespace",
          "[agent_loop][options]") {
    Harness h;
    h.registry.SetAttribution("mcp");
    REQUIRE(h.registry.ReserveNamespace("mcp__"));
    h.registry.ClearAttribution();
    auto owned = std::make_unique<OptionsProbeTool>("mcp__gh__probe");
    OptionsProbeTool& probe = *owned;
    std::vector<std::unique_ptr<tools::Tool>> batch;
    batch.push_back(std::move(owned));
    h.registry.ReplaceGroupTools("mcp__gh__", std::move(batch));

    h.provider.PushResponse(ToolUseResponse("tu1", "mcp__gh__probe"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build(PresetWithState("mcp", {{"servers", {"gh"}}}));
    h.loop->SetToolGroups({"mcp__gh__"});

    h.loop->RunTurn(UserText("go"));

    REQUIRE(probe.seen.size() == 1);
    CHECK(probe.seen[0] == nlohmann::json{{"servers", {"gh"}}});
}

TEST_CASE("a tool whose plugin bound no state for the preset gets none",
          "[agent_loop][options]") {
    Harness h;
    auto& probe = AddProbeOf(h, "tools-python", "probe");
    auto& unattributed = *[&] {
        auto owned = std::make_unique<OptionsProbeTool>("loose");
        auto* raw = owned.get();
        h.registry.Register(std::move(owned));
        return raw;
    }();

    h.provider.PushResponse(ToolUseResponse("tu1", "probe"));
    h.provider.PushResponse(ToolUseResponse("tu2", "loose"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build(PresetWithState("tools-fs", {{"key", 2}}));

    h.loop->RunTurn(UserText("go"));

    REQUIRE(probe.seen.size() == 1);
    CHECK(probe.seen[0].is_null());
    // A tool no plugin registered never sees any plugin's state.
    REQUIRE(unattributed.seen.size() == 1);
    CHECK(unattributed.seen[0].is_null());
}

// ---------------------------------------------------------------------------
// Whole-history summarizer, token-weighted replace share, compaction events
// ---------------------------------------------------------------------------

namespace {

agent::Compactor RecordingCompactor(std::size_t& seen_size) {
    return [&seen_size](std::span<const llm::Message> messages, llm::LlmProvider&,
                        const agent::CompactionRequest&) -> std::optional<agent::CompactionResult> {
        seen_size = messages.size();
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
}

llm::Message AssistantText(std::string text) {
    return llm::Message{llm::Role::Assistant, {llm::TextBlock{std::move(text)}}};
}

}  // namespace

TEST_CASE("compaction_replace_percent cuts by token weight, not message count",
          "[agent_loop][compaction]") {
    // Three small messages and one huge recent one: cutting by COUNT would keep
    // the huge one plus a small one (~all the tokens); 80% by WEIGHT folds
    // everything but the newest message, because that alone exceeds the 20%
    // keep budget -- and the newest message is always kept whole.
    Harness h;
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    config.compaction_replace_percent = 80;
    h.Build({}, config, RecordingCompactor(seen_size),
            agent::ResumeSeed{.history = {UserText(std::string(40, 'a')),
                                          AssistantText(std::string(40, 'b')),
                                          UserText(std::string(40, 'c')),
                                          AssistantText(std::string(4000, 'd'))}});

    const auto cut = h.loop->CompactNow();
    REQUIRE(cut.has_value());
    CHECK(*cut == 3);
    CHECK(seen_size == 4);  // the summarizer read the whole history
    REQUIRE(h.loop->history().size() == 2);
    CHECK(std::get<llm::TextBlock>(h.loop->history()[1].content.front()).text.size() == 4000);
}

TEST_CASE("the production cut selector honors compaction_replace_percent too",
          "[agent_loop][compaction]") {
    // main.cpp always sets the strategy's cut_selector (ProposeSummarizeCut);
    // the percent must reach it as a keep budget, not only the fallback path.
    agent::CompactionStrategyRegistry strategies;
    REQUIRE(strategies.Register("summarize", agent::MakeSummarizeCompactionStrategy()));
    Harness h;
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    config.compaction_replace_percent = 50;
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "summarize";
    h.Build({}, config, RecordingCompactor(seen_size),
            agent::ResumeSeed{.history = {UserText(std::string(400, 'a')),
                                          AssistantText(std::string(400, 'b')),
                                          UserText(std::string(400, 'c')),
                                          AssistantText(std::string(400, 'd'))}});

    const auto cut = h.loop->CompactNow();
    REQUIRE(cut.has_value());
    CHECK(*cut == 2);  // half the weight, equal-sized messages: two folded
}

TEST_CASE("an explicit compaction_keep_recent_tokens wins over the replace percent",
          "[agent_loop][compaction]") {
    Harness h;
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    config.compaction_replace_percent = 80;
    config.compaction_keep_recent_tokens = 1'000'000;  // covers everything
    h.Build({}, config, RecordingCompactor(seen_size),
            agent::ResumeSeed{.history = {UserText("a"), AssistantText("b"), UserText("c"),
                                          AssistantText("d")}});

    CHECK_FALSE(h.loop->CompactNow().has_value());
    CHECK(h.loop->history().size() == 4);
}

TEST_CASE("the kept tail loses its thinking blocks when the provider binds them to the prefix",
          "[agent_loop][compaction]") {
    // Thinking in the verbatim tail was produced against the pre-fold prefix;
    // newer Claude models reject replaying it once that prefix changed.
    Harness h;
    h.provider.binds_thinking = true;
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    h.UseCut(config,
             [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) { return std::size_t{2}; });
    llm::Message thought{llm::Role::Assistant,
                         {llm::ThinkingBlock{"reasoning", "", std::string("sig")},
                          llm::TextBlock{"answer"}}};
    h.Build({}, config, RecordingCompactor(seen_size),
            agent::ResumeSeed{.history = {UserText("q1"), thought, UserText("q2"), thought}});

    REQUIRE(h.loop->CompactNow().has_value());
    // The summarizer still saw the original blocks.
    CHECK(seen_size == 4);
    const auto& history = h.loop->history();
    REQUIRE(history.size() == 3);  // [summary, q2, answer]
    REQUIRE(history[2].content.size() == 1);
    CHECK(std::holds_alternative<llm::TextBlock>(history[2].content.front()));
}

TEST_CASE("a successful compaction reports one CompactionEvent with before/after sizes",
          "[agent_loop][compaction]") {
    Harness h;
    std::size_t seen_size = 0;
    h.Build({}, agent::LoopConfig{}, RecordingCompactor(seen_size));

    // What a backend reports for ~400 bytes and the system prompt.
    llm::ChatResponse ok = TextResponse("ok");
    ok.usage.input_tokens = 120;
    h.provider.PushResponse(ok);
    h.loop->RunTurn(UserText(std::string(400, 'x')));

    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(h.compaction_events.size() == 1);
    const auto& event = h.compaction_events.front();
    CHECK(event.trigger == "manual");
    CHECK(event.folded_messages == 1);
    // Both figures are the loop's count of the whole context, counted
    // whole on both sides of the fold (the anchor left out: the fold drops
    // it), so they compare.
    CHECK(event.tokens_before > 100);  // ~400 bytes at 4 per token, and more
    CHECK(event.tokens_after > 0);
    CHECK(event.tokens_after < event.tokens_before);
    // Beside the estimates, the backend's own count of the last request's
    // context -- input + cache, not the 5 output tokens: the status bar's basis.
    CHECK(event.reported_tokens_before == 120);
    CHECK(event.summary_text == "[summary]");
    // The record reached the store with the same figures.
    CHECK(h.store.checkpoint_meta.tokens_before == event.tokens_before);
    CHECK(h.store.checkpoint_meta.reported_tokens_before == 120);
    CHECK(h.store.checkpoint_meta.folded_messages == 1);
    CHECK(event.at_seq == h.store.last_appended_seq());
}

TEST_CASE("post_compact's payload carries the estimates and the backend's count",
          "[agent_loop][compaction][hooks]") {
    // context_tokens_before/_after are the event's estimates (one basis);
    // reported_tokens_before is the backend's count beside them, so an audit
    // sink sees the same three figures the chat row does.
    testing::TempDir arena;
    const auto log = arena.path() / "post_compact.json";
    minimal::config::HookActionConfig action;
    action.on = minimal::hooks::kPostCompact;
    action.command = "cat > '" + log.string() + "'";
    minimal::config::HooksConfig hooks_config;
    hooks_config.hooks.push_back(action);
    hooks::HookDispatcher dispatcher{common::DefaultLogger()};
    (void)dispatcher.Configure(hooks_config);

    Harness h;
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    config.hooks = &dispatcher;
    h.Build({}, config, RecordingCompactor(seen_size));
    h.provider.PushResponse(TextResponse("ok"));
    h.loop->RunTurn(UserText(std::string(400, 'x')));

    REQUIRE(h.loop->CompactNow().has_value());
    dispatcher.WaitForIdleForTesting();
    REQUIRE(h.compaction_events.size() == 1);
    const auto& event = h.compaction_events.front();
    std::ifstream in(log);
    const auto payload = nlohmann::json::parse(in);
    CHECK(payload.at("trigger") == "manual");
    CHECK(payload.at("context_tokens_before") == event.tokens_before);
    CHECK(payload.at("context_tokens_after") == event.tokens_after);
    // input 10 + no cache, without TextResponse's 5 output tokens.
    CHECK(payload.at("reported_tokens_before") == 10);
}

namespace {

// What main.cpp registers: core's summarize and the structured plugin's
// strategy, with the registry-wide stray-call replies on `config`.
void RegisterSummarizeAndStructured(agent::CompactionStrategyRegistry& strategies,
                                    agent::LoopConfig& config) {
    REQUIRE(strategies.Register("summarize", agent::MakeSummarizeCompactionStrategy()));
    // Registered as the plugin registers it: the summarizer reads the state
    // its own plugin bound for the preset.
    strategies.SetAttribution(std::string(compaction_structured::kPluginName));
    REQUIRE(strategies.Register(
        "structured", compaction_structured::MakeStructuredCompactionStrategy(
                          std::make_shared<compaction_structured::PromptStore>(
                              std::filesystem::path("/nonexistent-minimal-prompts")))));
    strategies.ClearAttribution();
    config.strategy_tool_replies = strategies.StrayCallReplies();
}

std::vector<std::string> RequestToolNames(const llm::ChatRequest& request) {
    std::vector<std::string> names;
    for (const auto& tool : request.tools) names.push_back(tool.name);
    return names;
}

}  // namespace

TEST_CASE("the session's strategy's request tools ride main requests; a stray call gets its reply",
          "[agent_loop][compaction]") {
    agent::LoopConfig config;
    agent::CompactionStrategyRegistry strategies;
    RegisterSummarizeAndStructured(strategies, config);
    Harness h;
    h.AddTool("read");
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "structured";
    h.provider.PushResponse(ToolUseResponse("rs1", "record_summary"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("go"));
    CHECK(result.stop_reason == llm::StopReason::EndTurn);

    const auto& first = h.provider.requests().front();
    REQUIRE(first.tools.size() == 2);
    CHECK(first.tools[0].name == "read");
    CHECK(first.tools[1].name == "record_summary");
    CHECK(first.tools[1].strict);

    // The stray call was answered, not executed.
    REQUIRE(h.store.messages.size() == 4);
    const auto* answered = std::get_if<llm::ToolResultBlock>(&h.store.messages[2].content.front());
    REQUIRE(answered != nullptr);
    CHECK(answered->is_error);
    CHECK(std::get<llm::TextBlock>(answered->content.front()).text.find("only used") !=
          std::string::npos);
}

TEST_CASE("a preset's record_summary definition and prompt are the ones the session uses",
          "[agent_loop][compaction]") {
    // The plugin's definition builder froze the preset's record_summary on it
    // at resolve, and its binder the prompt: the request declares the one,
    // and the compaction validates and renders with the other.
    agent::LoopConfig config;
    agent::CompactionStrategyRegistry strategies;
    RegisterSummarizeAndStructured(strategies, config);
    Harness h;
    h.AddTool("read");
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "structured";
    std::vector<std::string> ignored;
    const auto prompt = std::make_shared<const compaction_structured::StructuredPrompt>(
        compaction_structured::ParseStructuredPrompt(
            "---\n"
            "description: Save the gist.\n"
            "schema: {type: object, additionalProperties: false, required: [gist],"
            " properties: {gist: {type: string}}}\n"
            "render: 'GIST: {{ gist }}'\n"
            "---\nSay the gist.\n",
            ignored));
    agent::AgentPreset preset;
    preset.tool_definition_overrides["record_summary"] = prompt->tool;
    preset.plugin_states[std::string(compaction_structured::kPluginName)] = prompt;
    h.provider.PushResponse(TextResponse("done"));
    h.provider.PushResponse(ToolUseResponse("rs1", "record_summary", {{"gist", "the gist"}}));
    h.Build(preset, config);

    (void)h.loop->RunTurn(UserText("go"));
    const auto& first = h.provider.requests().front();
    REQUIRE(first.tools.size() == 2);
    CHECK(first.tools[1].name == "record_summary");
    CHECK(first.tools[1].description == "Save the gist.");
    CHECK(first.tools[1].input_schema == prompt->tool.input_schema);

    REQUIRE(h.loop->CompactNow().has_value());
    const auto& summarizer = h.provider.requests().back();
    CHECK(std::get<llm::TextBlock>(summarizer.messages.back().content.front()).text ==
          "Say the gist.\n");
    CHECK(std::get<llm::TextBlock>(h.loop->history().front().content.front()).text ==
          "GIST: the gist");
}

TEST_CASE("a summarize session declares no record_summary, and still answers a stray call to it",
          "[agent_loop][compaction]") {
    // Another strategy's tool would cost every request its tokens; a call to
    // it (the session offered it before a /reload) is still answered.
    agent::LoopConfig config;
    agent::CompactionStrategyRegistry strategies;
    RegisterSummarizeAndStructured(strategies, config);
    Harness h;
    h.AddTool("read");
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "summarize";
    h.provider.PushResponse(ToolUseResponse("rs1", "record_summary"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, config);

    const auto result = h.loop->RunTurn(UserText("go"));
    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(RequestToolNames(h.provider.requests().front()) == std::vector<std::string>{"read"});
    REQUIRE(h.store.messages.size() == 4);
    const auto* answered = std::get_if<llm::ToolResultBlock>(&h.store.messages[2].content.front());
    REQUIRE(answered != nullptr);
    CHECK(answered->is_error);
    CHECK(std::get<llm::TextBlock>(answered->content.front()).text.find("only used") !=
          std::string::npos);
}

TEST_CASE("a preset's strategy decides the declared tools over the settings-level one",
          "[agent_loop][compaction]") {
    agent::LoopConfig config;
    agent::CompactionStrategyRegistry strategies;
    RegisterSummarizeAndStructured(strategies, config);
    Harness h;
    h.AddTool("read");
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "summarize";
    agent::AgentPreset preset;
    preset.compaction_strategy = "structured";
    h.provider.PushResponse(TextResponse("done"));
    h.Build(preset, config);

    (void)h.loop->RunTurn(UserText("go"));
    CHECK(RequestToolNames(h.provider.requests().front()) ==
          std::vector<std::string>{"read", "record_summary"});
    CHECK(h.loop->EffectiveCompactionStrategy() == "structured");
}

TEST_CASE("a changed settings-level strategy moves the next request's tools",
          "[agent_loop][compaction][hot_reload]") {
    // What /reload applies (AgentLoop::SetCompactionStrategy): the cached
    // system-and-tools is rebuilt, so the next request declares the new
    // strategy's tools and the next compaction uses it.
    agent::LoopConfig config;
    agent::CompactionStrategyRegistry strategies;
    RegisterSummarizeAndStructured(strategies, config);
    Harness h;
    h.AddTool("read");
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "summarize";
    h.provider.PushResponse(TextResponse("one"));
    h.provider.PushResponse(TextResponse("two"));
    h.provider.PushResponse(TextResponse("three"));
    h.Build({}, config);

    (void)h.loop->RunTurn(UserText("go"));
    CHECK(h.loop->EffectiveCompactionStrategy() == "summarize");
    h.loop->SetCompactionStrategy("structured");
    CHECK(h.loop->EffectiveCompactionStrategy() == "structured");
    (void)h.loop->RunTurn(UserText("again"));
    h.loop->SetCompactionStrategy("summarize");
    (void)h.loop->RunTurn(UserText("and again"));

    const auto& requests = h.provider.requests();
    REQUIRE(requests.size() == 3);
    CHECK(RequestToolNames(requests[0]) == std::vector<std::string>{"read"});
    CHECK(RequestToolNames(requests[1]) == std::vector<std::string>{"read", "record_summary"});
    CHECK(RequestToolNames(requests[2]) == std::vector<std::string>{"read"});
}

TEST_CASE("an unregistered settings-level strategy compacts with the built-in and declares nothing",
          "[agent_loop][compaction]") {
    agent::LoopConfig config;
    agent::CompactionStrategyRegistry strategies;
    RegisterSummarizeAndStructured(strategies, config);
    Harness h;
    h.AddTool("read");
    h.compaction_strategies = &strategies;
    config.compaction_strategy = "drop-oldest";
    h.provider.PushResponse(TextResponse("done"));
    h.provider.PushResponse(TextResponse("the free-text summary"));
    agent::AgentPreset preset;
    preset.compression_prompt = "Summarize.";
    h.Build(preset, config);

    (void)h.loop->RunTurn(UserText("go"));
    CHECK(RequestToolNames(h.provider.requests().front()) == std::vector<std::string>{"read"});
    CHECK(h.loop->EffectiveCompactionStrategy().empty());

    // The built-in compactor: the free-text reply is the summary.
    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(h.provider.requests().size() == 2);
    CHECK(RequestToolNames(h.provider.requests()[1]) == std::vector<std::string>{"read"});
    CHECK(std::get<llm::TextBlock>(h.loop->history().front().content.front())
              .text.ends_with("the free-text summary"));
}

TEST_CASE("an over-limit tool input is refused with the limit, never the setting's name",
          "[agent_loop]") {
    // Model text says what to do; settings.json's key is the operator's.
    Harness h;
    h.AddTool("read");
    agent::LoopConfig config;
    config.max_tool_input_bytes = 16;
    h.provider.PushResponse(ToolUseResponse("tu1", "read", {{"path", std::string(64, 'p')}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, config);
    (void)h.loop->RunTurn(UserText("go"));

    REQUIRE(h.store.messages.size() >= 3);
    const auto* refused = std::get_if<llm::ToolResultBlock>(&h.store.messages[2].content.front());
    REQUIRE(refused != nullptr);
    CHECK(refused->is_error);
    const std::string& text = std::get<llm::TextBlock>(refused->content.front()).text;
    CHECK(text.find("over the 16-byte limit") != std::string::npos);
    CHECK(text.find("max_input_bytes") == std::string::npos);
}

TEST_CASE("an over-limit tool input that is not UTF-8 is refused, not a failed turn",
          "[agent_loop]") {
    // The size check serializes the input; a strict dump would throw on the
    // bytes below and take the whole turn down with it.
    Harness h;
    h.AddTool("read");
    agent::LoopConfig config;
    config.max_tool_input_bytes = 16;
    const std::string not_utf8(32, '\xff');
    h.provider.PushResponse(ToolUseResponse("tu1", "read", {{"path", not_utf8}}));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, config);
    const auto result = h.loop->RunTurn(UserText("go"));
    CHECK(result.stop_reason == llm::StopReason::EndTurn);

    REQUIRE(h.store.messages.size() >= 3);
    const auto* refused = std::get_if<llm::ToolResultBlock>(&h.store.messages[2].content.front());
    REQUIRE(refused != nullptr);
    CHECK(refused->is_error);
    CHECK(std::get<llm::TextBlock>(refused->content.front()).text.find("-byte limit") !=
          std::string::npos);
}

TEST_CASE("a provider that does not bind thinking keeps the tail's thinking",
          "[agent_loop][compaction]") {
    Harness h;   // binds_thinking = false: every chat-completions backend
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    h.UseCut(config,
             [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) { return std::size_t{2}; });
    // Unsigned, with a producer: chat-completions reasoning, which the
    // provider replays to its model -- DeepSeek refuses a tool round whose
    // retained assistant turn lost it.
    llm::ThinkingBlock reasoning{"reasoning"};
    reasoning.producer = "m";
    llm::Message thought{llm::Role::Assistant, {reasoning, llm::TextBlock{"answer"}}};
    h.Build({}, config, RecordingCompactor(seen_size),
            agent::ResumeSeed{.history = {UserText("q1"), thought, UserText("q2"), thought}});

    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(h.loop->history().size() == 3);
    REQUIRE(h.loop->history()[2].content.size() == 2);
    const auto& kept = std::get<llm::ThinkingBlock>(h.loop->history()[2].content[0]);
    CHECK(kept.text == "reasoning");
    CHECK(kept.producer == "m");
}

TEST_CASE("a checkpoint resume drops thinking only from the messages the fold kept",
          "[agent_loop][compaction]") {
    // Seed = [summary, seq 5 (kept by the fold), seq 6 (after the fold)]:
    // seq 6's thinking was produced against the post-fold prefix the resume
    // reproduces, so it stays.
    Harness h;
    h.provider.binds_thinking = true;
    llm::Message thought{llm::Role::Assistant,
                         {llm::ThinkingBlock{"reasoning", "", std::string("sig")},
                          llm::TextBlock{"answer"}}};
    h.Build({}, agent::LoopConfig{}, {},
            agent::ResumeSeed{.history = {UserText("[summary]"), thought, thought},
                              .first_persisted_seq = 5,
                              .head_is_summary = true,
                              .kept_through_seq = 5});

    const auto& history = h.loop->history();
    REQUIRE(history.size() == 3);
    CHECK(history[1].content.size() == 1);
    CHECK(history[2].content.size() == 2);
}

TEST_CASE("the record_summary definition stays small: it rides every request",
          "[agent_loop][compaction]") {
    const auto definition = compaction_structured::MakeDefaultPrompt("")->tool;
    const auto bytes = definition.description.size() + definition.input_schema.dump().size();
    // ~210 estimated tokens at most. Raised from 800 for user_instructions: a
    // field is a deliberate cost; guidance creeping into the schema is not
    // (it belongs in prompts/compression-structured.md, sent only at compaction).
    CHECK(bytes < 850);
}

// ---------------------------------------------------------------------------
// Auto-compaction sanity guards
// ---------------------------------------------------------------------------

TEST_CASE("a trigger at or below the fixed context never compacts and says so once",
          "[agent_loop][compaction]") {
    Harness h;
    std::size_t seen_size = 0;
    agent::AgentPreset preset;
    preset.system_prompt = std::string(4000, 's');   // ~1000 estimated tokens, unremovable
    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(ToolUseResponse("tu2", "read"));
    h.provider.PushResponse(TextResponse("done"));
    h.AddTool("read");
    h.Build(std::move(preset),
            agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(12)},
            RecordingCompactor(seen_size));

    h.loop->RunTurn(UserText("go"));

    CHECK(seen_size == 0);   // the summarizer never ran
    REQUIRE(h.compaction_events.size() == 1);   // one notice, not one per round
    CHECK(h.compaction_events[0].skipped);
    CHECK(h.compaction_events[0].warning.find("not above the fixed context") !=
          std::string::npos);
    CHECK(h.store.checkpoint_meta.skipped);
    // No request had reported usage when the notice fired: no reported
    // figure, rather than an estimate passed off as one.
    CHECK(h.compaction_events[0].reported_tokens_before == 0);
}

TEST_CASE("the fixed-context notice is said again for another preset, once each",
          "[agent_loop][compaction]") {
    // The latch holds what it warned about: an /agent switch into the same
    // misconfiguration under another preset is a new line, a turn on the
    // same one is not.
    Harness h;
    std::size_t seen_size = 0;
    agent::AgentPreset preset;
    preset.key = "first";
    preset.system_prompt = std::string(4000, 's');
    for (int i = 0; i < 3; ++i) h.provider.PushResponse(TextResponse("done"));
    h.Build(preset,
            agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(12)},
            RecordingCompactor(seen_size));

    h.loop->RunTurn(UserText("go"));
    h.loop->RunTurn(UserText("again"));
    CHECK(h.compaction_events.size() == 1);

    preset.key = "second";
    h.loop->SetPreset(preset);
    h.loop->RunTurn(UserText("on the other preset"));
    REQUIRE(h.compaction_events.size() == 2);
    CHECK(h.compaction_events[1].warning.find("not above the fixed context") !=
          std::string::npos);
}

TEST_CASE("an auto trigger firing right after an auto compaction halts with a notice",
          "[agent_loop][compaction]") {
    Harness h;
    int calls = 0;
    auto compactor = [&calls](std::span<const llm::Message>, llm::LlmProvider&,
                              const agent::CompactionRequest&) {
        ++calls;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.AddTool("read");
    // Every response reports 10 in + 5 out = 15 > trigger 12: the fold can
    // never get under it.
    for (int i = 0; i < 4; ++i) h.provider.PushResponse(ToolUseResponse("tu" + std::to_string(i), "read"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(12)},
            compactor);

    h.loop->RunTurn(UserText("go"));

    CHECK(calls == 1);   // compacted once, then stopped instead of every round
    REQUIRE(h.compaction_events.size() == 2);
    CHECK_FALSE(h.compaction_events[0].skipped);
    CHECK(h.compaction_events[1].skipped);
    CHECK(h.compaction_events[1].warning.find("right after the previous compaction") !=
          std::string::npos);
}

TEST_CASE("a compaction that barely shrinks the history carries a warning",
          "[agent_loop][compaction]") {
    Harness h;
    // The summary is as large as everything it replaced.
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText(std::string(800, 'x')), 0};
    };
    agent::LoopConfig config;
    h.UseCut(config,
             [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) { return std::size_t{2}; });
    h.Build({}, config, compactor,
            agent::ResumeSeed{.history = {UserText(std::string(400, 'a')),
                                          AssistantText(std::string(400, 'b')),
                                          UserText("c"), AssistantText("d")}});

    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(h.compaction_events.size() == 1);
    CHECK_FALSE(h.compaction_events[0].skipped);
    CHECK(h.compaction_events[0].warning.find("freed little") != std::string::npos);
}

TEST_CASE("an effective compaction carries no warning", "[agent_loop][compaction]") {
    Harness h;
    std::size_t seen_size = 0;
    agent::LoopConfig config;
    config.compaction_replace_percent = 80;
    h.Build({}, config, RecordingCompactor(seen_size),
            agent::ResumeSeed{.history = {UserText(std::string(4000, 'a')),
                                          AssistantText(std::string(4000, 'b')),
                                          UserText("c"), AssistantText("d")}});
    REQUIRE(h.loop->CompactNow().has_value());
    REQUIRE(h.compaction_events.size() == 1);
    CHECK(h.compaction_events[0].warning.empty());
}

// --- tools::ToolResult::turn_result: a tool finishing the turn -------------

TEST_CASE("a tool's turn result ends the turn after its round: EndTurn, result kept, round persisted",
          "[agent_loop][turn_result]") {
    Harness h;
    auto& submit = h.AddTool("submit");
    submit.set_turn_result(nlohmann::json{{"answer", 42}});
    auto& other = h.AddTool("other");
    // No response after the tool round: a provider call following the
    // submission would fail the turn instead of ending it.
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "other"}, {"t2", "submit"}}));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.provider_calls == 1);
    REQUIRE(result.turn_result.has_value());
    CHECK(*result.turn_result == nlohmann::json{{"answer", 42}});
    CHECK(other.calls.size() == 1);  // the round's other call still ran
    REQUIRE(h.store.messages.size() == 3);  // user, assistant, results
    CHECK(h.store.messages[2].content.size() == 2);
}

TEST_CASE("a tool's turn failure ends the turn the same way, carrying the reason",
          "[agent_loop][turn_result]") {
    Harness h;
    auto& fail = h.AddTool("fail");
    fail.set_turn_failure("the text has no grand total");
    h.provider.PushResponse(ToolUseResponse("t1", "fail"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.provider_calls == 1);
    CHECK_FALSE(result.turn_result.has_value());
    REQUIRE(result.turn_failure.has_value());
    CHECK(*result.turn_failure == "the text has no grand total");
}

TEST_CASE("a result submitted on the last round is flagged as at the ceiling",
          "[agent_loop][turn_result][subagent]") {
    // The last round's notice asks for whatever the node has: a value
    // submitted then may be partial, and exit 0 made it indistinguishable
    // from one submitted with budget to spare.
    Harness h;
    h.AddTool("read");
    auto& submit = h.AddTool("submit");
    submit.set_turn_result(nlohmann::json{{"answer", 1}});
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{});

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(result.turn_result.has_value());
    CHECK(result.hit_max_turns);
}

TEST_CASE("a result submitted with rounds to spare is not flagged",
          "[agent_loop][turn_result][subagent]") {
    Harness h;
    auto& submit = h.AddTool("submit");
    submit.set_turn_result(nlohmann::json{{"answer", 1}});
    h.provider.PushResponse(ToolUseResponse("t0", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{});

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_result.has_value());
    CHECK_FALSE(result.hit_max_turns);
}

TEST_CASE("an error result never finishes the turn, whatever turn_result it carries",
          "[agent_loop][turn_result]") {
    Harness h;
    auto& submit = h.AddTool("submit");
    submit.set_turn_result(nlohmann::json{{"answer", 1}});
    submit.set_is_error(true);
    h.provider.PushResponse(ToolUseResponse("t1", "submit"));
    h.provider.PushResponse(TextResponse("gave up"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK(result.provider_calls == 2);
    CHECK_FALSE(result.turn_result.has_value());
}

TEST_CASE("the first turn result in block order wins", "[agent_loop][turn_result]") {
    Harness h;
    h.AddTool("first").set_turn_result(nlohmann::json("one"));
    h.AddTool("second").set_turn_result(nlohmann::json("two"));
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "second"}, {"t2", "first"}}));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_result.has_value());
    CHECK(*result.turn_result == nlohmann::json("two"));
}

// --- preset tool_choice: required -------------------------------------------

TEST_CASE("tool_choice required rides main-loop requests that offer tools", "[agent_loop][tool_choice]") {
    Harness h;
    h.AddTool("alpha");
    h.provider.PushResponse(TextResponse("ok"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    h.Build(preset);

    CHECK(h.loop->BuildChatRequest().tool_choice.kind == llm::ToolChoiceKind::Required);
}

TEST_CASE("tool_choice stays auto by default, and with no tools on offer", "[agent_loop][tool_choice]") {
    SECTION("default preset") {
        Harness h;
        h.AddTool("alpha");
        h.provider.PushResponse(TextResponse("ok"));
        h.Build();
        CHECK(h.loop->BuildChatRequest().tool_choice.kind == llm::ToolChoiceKind::Auto);
    }
    SECTION("required, but nothing to call") {
        Harness h;
        h.provider.PushResponse(TextResponse("ok"));
        agent::AgentPreset preset;
        preset.tool_choice = agent::PresetToolChoice::Required;
        h.Build(preset);
        CHECK(h.loop->BuildChatRequest().tool_choice.kind == llm::ToolChoiceKind::Auto);
    }
}

// --- preset tool_choice: final ----------------------------------------------

TEST_CASE("tool_choice final: rounds are free, a prose ending gets one forced request",
          "[agent_loop][tool_choice]") {
    // The node contract without a forced call on every request: the model
    // works freely, and only an ending in prose costs one more request.
    Harness h;
    h.AddTool("read");
    h.AddTool("submit").set_turn_result(nlohmann::json{{"answer", 42}});
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(TextResponse("the answer is 42"));
    h.provider.PushResponse(ToolUseResponse("t2", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Final;
    h.Build(preset);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(result.turn_result.has_value());
    CHECK(*result.turn_result == nlohmann::json{{"answer", 42}});
    REQUIRE(h.provider.call_count() == 3);
    const auto& requests = h.provider.requests();
    CHECK(requests[0].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(requests[1].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(requests[2].tool_choice.kind == llm::ToolChoiceKind::Required);
    // The forced request carries the prose reply, then the tagged reminder --
    // persisted, and never taken for something the user typed.
    const auto& forced = requests[2].messages;
    REQUIRE(forced.size() >= 2);
    CHECK(llm::TextOf(forced[forced.size() - 2]) == "the answer is 42");
    CHECK(llm::TextOf(forced.back()).starts_with(common::kTurnEndTag));
    CHECK_FALSE(agent::IsUserTextMessage(forced.back()));
    // Core cannot know whether the preset has a failure tool, so the
    // reminder names one only conditionally -- and offers no partial result,
    // which a strict result schema would reject.
    const std::string reminder = llm::TextOf(forced.back());
    CHECK(reminder.find("If the task cannot be done, report that through the tool for it, if "
                        "you have one.") != std::string::npos);
    CHECK(reminder.find("part of the result") == std::string::npos);
}

TEST_CASE("tool_choice final: a forced request answered in prose ends the turn",
          "[agent_loop][tool_choice]") {
    // A backend that ignores tool_choice must not loop: one reminder, then
    // the turn ends as it would have, with no result.
    Harness h;
    h.AddTool("submit").set_turn_result(nlohmann::json(1));
    h.provider.PushResponse(TextResponse("done"));
    h.provider.PushResponse(TextResponse("still done"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Final;
    h.Build(preset);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::EndTurn);
    CHECK_FALSE(result.turn_result.has_value());
    CHECK(h.provider.call_count() == 2);
    CHECK(result.final_text == "still done");
}

TEST_CASE("tool_choice final: a reminder follows each prose ending after real work",
          "[agent_loop][tool_choice]") {
    // The forced request may call a working tool instead of the submitting
    // one; the turn goes on freely, and a later prose ending is reminded
    // again -- never two forced requests in a row.
    Harness h;
    h.AddTool("read");
    h.AddTool("submit").set_turn_result(nlohmann::json(7));
    h.provider.PushResponse(TextResponse("let me think"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(TextResponse("it is 7"));
    h.provider.PushResponse(ToolUseResponse("t2", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Final;
    h.Build(preset);

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_result.has_value());
    CHECK(*result.turn_result == nlohmann::json(7));
    REQUIRE(h.provider.call_count() == 4);
    const auto& requests = h.provider.requests();
    CHECK(requests[0].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(requests[1].tool_choice.kind == llm::ToolChoiceKind::Required);
    CHECK(requests[2].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(requests[3].tool_choice.kind == llm::ToolChoiceKind::Required);
}

TEST_CASE("tool_choice final: no reminder for a cut reply or a turn with nothing to call",
          "[agent_loop][tool_choice]") {
    SECTION("MaxTokens ends as itself") {
        Harness h;
        h.AddTool("submit").set_turn_result(nlohmann::json(1));
        h.provider.PushResponse(TextResponse("trunc", llm::StopReason::MaxTokens));
        agent::AgentPreset preset;
        preset.tool_choice = agent::PresetToolChoice::Final;
        h.Build(preset);
        const auto result = h.loop->RunTurn(UserText("go"));
        CHECK(result.stop_reason == llm::StopReason::MaxTokens);
        CHECK(h.provider.call_count() == 1);
    }
    SECTION("no tools on offer") {
        Harness h;
        h.provider.PushResponse(TextResponse("ok"));
        agent::AgentPreset preset;
        preset.tool_choice = agent::PresetToolChoice::Final;
        h.Build(preset);
        h.loop->RunTurn(UserText("go"));
        CHECK(h.provider.call_count() == 1);
    }
}

TEST_CASE("tool_choice final: the last round's nudge demands nothing; the yank demands the call",
          "[agent_loop][tool_choice][subagent]") {
    Harness h;
    h.AddTool("read");
    h.AddTool("submit").set_turn_result(nlohmann::json(1));
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(ToolUseResponse("t2", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Final;
    h.Build(preset, agent::LoopConfig{.max_turns = 2});

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.hit_max_turns);
    REQUIRE(result.turn_result.has_value());
    REQUIRE(h.provider.call_count() == 3);
    const auto& requests = h.provider.requests();
    CHECK(requests[0].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(requests[1].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(llm::TextOf(requests[1].messages.back()).starts_with(common::kFinalRoundTag));
    CHECK(requests[2].tool_choice.kind == llm::ToolChoiceKind::Required);
}

// --- the last round of a preset that ends through a tool --------------------

namespace {

std::vector<std::string> ToolNames(const llm::ChatRequest& request) {
    std::vector<std::string> names;
    for (const auto& definition : request.tools) names.push_back(definition.name);
    return names;
}

// How many messages of `messages` open with the loop's notice `tag`.
std::size_t NoticeCount(std::span<const llm::Message> messages, std::string_view tag) {
    return static_cast<std::size_t>(
        std::count_if(messages.begin(), messages.end(), [tag](const llm::Message& message) {
            return llm::TextOf(message).starts_with(tag);
        }));
}

const std::vector<std::string> kAllTools{"fail", "grep", "read", "submit"};
const std::vector<std::string> kEndingTools{"fail", "submit"};
constexpr std::string_view kRefusal =
    "Not run: this turn's tool-round budget is spent. Finish now with `fail` or `submit`.";

// read, grep, and the two tools that end the turn, under `steps`.
FakeTool& BuildNode(Harness& h, agent::PresetToolChoice choice, int steps = 2) {
    auto& read = h.AddTool("read");
    h.AddTool("grep");
    h.AddTool("submit").set_turn_result(nlohmann::json{{"answer", 1}});
    h.AddTool("fail").set_turn_failure("cannot");
    agent::AgentPreset preset;
    preset.tool_choice = choice;
    preset.steps = steps;
    h.Build(preset, agent::LoopConfig{});
    return read;
}

}  // namespace

TEST_CASE("last round, first tier: the tools stay whole and a call that cannot end the turn is "
          "refused unrun",
          "[agent_loop][tool_choice][subagent]") {
    // Given every tool, models spent that round on one more search and ended
    // with no result. The array stays whole: it leads the cached prefix.
    agent::PresetToolChoice choice = agent::PresetToolChoice::Required;
    SECTION("required") {}
    SECTION("final") { choice = agent::PresetToolChoice::Final; }
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(ToolUseResponse("t2", "submit"));
    auto& read = BuildNode(h, choice);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(read.calls.size() == 1);  // the last round's read was refused, not run
    REQUIRE(h.provider.call_count() == 3);
    const auto& requests = h.provider.requests();
    CHECK(ToolNames(requests[0]) == kAllTools);
    CHECK(ToolNames(requests[1]) == kAllTools);
    // The nudge demands nothing a normal round does not.
    CHECK(requests[1].tool_choice.kind == requests[0].tool_choice.kind);
    // The notice names the tools that end the turn.
    const std::string notice = llm::TextOf(requests[1].messages.back());
    CHECK(notice.starts_with(common::kFinalRoundTag));
    CHECK(notice.find("only a call to `fail` or `submit` runs in it") != std::string::npos);
    const auto& refused = requests[2].messages.back();
    REQUIRE(refused.content.size() == 1);
    CHECK(std::get<llm::ToolResultBlock>(refused.content[0]).is_error);
    CHECK(ResultText(refused, 0) == kRefusal);
    REQUIRE(result.turn_result.has_value());
    CHECK(result.hit_max_turns);
}

TEST_CASE("last round, first tier: a malformed call that cannot end the turn is refused, not "
          "asked to be resent",
          "[agent_loop][tool_choice][subagent]") {
    // "Send the call again" would be false advice: it would be refused.
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    llm::ChatResponse cut = ToolUseResponse("t1", "read");
    std::get<llm::ToolUseBlock>(cut.content.front()).malformed_input = "unexpected end";
    h.provider.PushResponse(std::move(cut));
    h.provider.PushResponse(ToolUseResponse("t2", "submit"));
    BuildNode(h, agent::PresetToolChoice::Required);

    h.loop->RunTurn(UserText("go"));

    REQUIRE(h.provider.call_count() == 3);
    CHECK(ResultText(h.provider.requests()[2].messages.back(), 0) == kRefusal);
}

TEST_CASE("last round: an ending call in the first tier ends the turn, with no second tier",
          "[agent_loop][tool_choice][subagent]") {
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "submit"));
    BuildNode(h, agent::PresetToolChoice::Required);

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_result.has_value());
    CHECK(result.hit_max_turns);
    REQUIRE(h.provider.call_count() == 2);
    CHECK(ToolNames(h.provider.requests()[1]) == kAllTools);
}

TEST_CASE("last round, second tier: only after a first-tier miss, narrowed and forced",
          "[agent_loop][tool_choice][subagent]") {
    agent::PresetToolChoice choice = agent::PresetToolChoice::Required;
    llm::ChatResponse prose = TextResponse("I think I am done");
    SECTION("required, prose") {}
    SECTION("required, thinking alone") {
        prose.content = {llm::ThinkingBlock{"submit next", "", std::string("sig")}};
    }
    SECTION("final, prose") { choice = agent::PresetToolChoice::Final; }
    SECTION("final, thinking alone") {
        choice = agent::PresetToolChoice::Final;
        prose.content = {llm::ThinkingBlock{"submit next", "", std::string("sig")}};
    }
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(std::move(prose));
    h.provider.PushResponse(ToolUseResponse("t1", "fail"));
    BuildNode(h, choice);

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_failure.has_value());
    CHECK(result.hit_max_turns);
    REQUIRE(h.provider.call_count() == 3);
    const auto& requests = h.provider.requests();
    CHECK(ToolNames(requests[1]) == kAllTools);
    CHECK(ToolNames(requests[2]) == kEndingTools);
    CHECK(requests[2].tool_choice.kind == llm::ToolChoiceKind::Required);
    // One reminder opens it, after the one final-round notice.
    const auto& messages = requests[2].messages;
    CHECK(llm::TextOf(messages.back()).starts_with(common::kTurnEndTag));
    CHECK(NoticeCount(messages, common::kTurnEndTag) == 1);
    CHECK(NoticeCount(messages, common::kFinalRoundTag) == 1);
}

TEST_CASE("last round: a cut or stopped first tier opens no second tier",
          "[agent_loop][tool_choice][subagent]") {
    // Only a clean end without the call opens it; a cut ends as itself.
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(TextResponse("trunc", llm::StopReason::MaxTokens));
    BuildNode(h, agent::PresetToolChoice::Required);

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.stop_reason == llm::StopReason::MaxTokens);
    CHECK(h.provider.call_count() == 2);
}

TEST_CASE("last round: a cancelled second tier reports the cancel, not the ceiling",
          "[agent_loop][tool_choice][subagent][cancel]") {
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(TextResponse("", llm::StopReason::Cancelled));
    BuildNode(h, agent::PresetToolChoice::Required);

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(h.provider.call_count() == 3);
    CHECK(result.stop_reason == llm::StopReason::Cancelled);
    CHECK_FALSE(result.hit_max_turns);
}

TEST_CASE("last round: a mixed first tier runs only the ending call; an ignored second tier "
          "ends the turn",
          "[agent_loop][tool_choice][subagent]") {
    agent::PresetToolChoice choice = agent::PresetToolChoice::Required;
    SECTION("required") {}
    SECTION("final") { choice = agent::PresetToolChoice::Final; }
    Harness h;
    auto& read = h.AddTool("read");
    auto& submit = h.AddTool("submit");
    submit.set_turn_result(nlohmann::json(1));
    submit.set_is_error(true);  // an invalid submission: the turn goes on
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(MultiToolUseResponse({{"t1", "read"}, {"t2", "submit"}}));
    // The second tier, answered by a backend that ignores tool_choice.
    h.provider.PushResponse(ToolUseResponse("t3", "read"));
    agent::AgentPreset preset;
    preset.tool_choice = choice;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{});

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(read.calls.size() == 1);
    CHECK(submit.calls.size() == 1);
    REQUIRE(h.provider.call_count() == 3);
    const auto& grace = h.provider.requests()[2];
    const auto& answered = grace.messages.back();
    REQUIRE(answered.content.size() == 2);
    CHECK(ResultText(answered, 0).starts_with("Not run:"));
    CHECK(ResultText(answered, 1) == "ok");  // the submission ran
    CHECK(ToolNames(grace) == std::vector<std::string>{"submit"});
    CHECK(grace.tool_choice.kind == llm::ToolChoiceKind::Required);
    // Bounded: no third request, the turn ends at the ceiling with no result,
    // the second tier's own call answered and persisted.
    CHECK(result.hit_max_turns);
    CHECK_FALSE(result.turn_result.has_value());
    REQUIRE(!h.store.messages.empty());
    const auto& last = std::get<llm::ToolResultBlock>(h.store.messages.back().content.at(0));
    CHECK(last.tool_use_id == "t3");
    CHECK(ResultText(h.store.messages.back(), 0).starts_with("Not run:"));
}

TEST_CASE("last round after a turn-end reminder: the notice still comes, the second tier at "
          "most once",
          "[agent_loop][tool_choice][subagent]") {
    // A reminder at round N-1 and the last round coincide: the last round
    // still learns the budget is spent and which calls run.
    const auto run = [](agent::PresetToolChoice choice) {
        Harness h;
        h.provider.PushResponse(ToolUseResponse("t0", "read"));
        h.provider.PushResponse(TextResponse("I think I am done"));  // round 2: reminded

        SECTION("a last round in prose gets the yank: the nudge demanded nothing") {
            h.provider.PushResponse(TextResponse("still done"));
            h.provider.PushResponse(ToolUseResponse("t2", "submit"));
            BuildNode(h, choice, /*steps=*/3);

            const auto result = h.loop->RunTurn(UserText("go"));

            REQUIRE(h.provider.call_count() == 4);
            const auto& requests = h.provider.requests();
            const auto& nudge = requests[2].messages;
            CHECK(llm::TextOf(nudge.back()).starts_with(common::kFinalRoundTag));
            CHECK(llm::TextOf(nudge[nudge.size() - 2]).starts_with(common::kTurnEndTag));
            // The reminder's demand does not reach the nudge.
            CHECK(requests[2].tool_choice.kind == requests[0].tool_choice.kind);
            CHECK(ToolNames(requests[3]) == kEndingTools);
            CHECK(requests[3].tool_choice.kind == llm::ToolChoiceKind::Required);
            CHECK(result.hit_max_turns);
            REQUIRE(result.turn_result.has_value());
            CHECK(NoticeCount(h.store.messages, common::kTurnEndTag) == 2);
        }
        SECTION("a last round with a call that cannot end the turn gets the second tier once") {
            h.provider.PushResponse(ToolUseResponse("t1", "read"));
            h.provider.PushResponse(ToolUseResponse("t2", "submit"));
            auto& read = BuildNode(h, choice, /*steps=*/3);

            const auto result = h.loop->RunTurn(UserText("go"));

            CHECK(read.calls.size() == 1);
            REQUIRE(h.provider.call_count() == 4);
            const auto& requests = h.provider.requests();
            CHECK(llm::TextOf(requests[2].messages.back()).starts_with(common::kFinalRoundTag));
            CHECK(ToolNames(requests[2]) == kAllTools);
            CHECK(ToolNames(requests[3]) == kEndingTools);
            CHECK(ResultText(requests[3].messages.back(), 0) == kRefusal);
            CHECK(NoticeCount(requests[3].messages, common::kTurnEndTag) == 1);
            REQUIRE(result.turn_result.has_value());
            CHECK(result.hit_max_turns);
        }
    };
    SECTION("required") { run(agent::PresetToolChoice::Required); }
    SECTION("final") { run(agent::PresetToolChoice::Final); }
}

TEST_CASE("a last round with no tool that ends the turn refuses its calls; the yank turns tools "
          "off",
          "[agent_loop][tool_choice][subagent]") {
    // Nothing to finish with: the answer can only be a reply.
    Harness h;
    auto& read = h.AddTool("read");
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(TextResponse("what I found"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{});

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.hit_max_turns);
    CHECK(read.calls.size() == 1);
    REQUIRE(h.provider.call_count() == 3);
    const auto& requests = h.provider.requests();
    CHECK(ToolNames(requests[1]) == std::vector<std::string>{"read"});
    CHECK(requests[1].tool_choice.kind == llm::ToolChoiceKind::Required);
    const std::string notice = llm::TextOf(requests[1].messages.back());
    CHECK(notice.starts_with(common::kFinalRoundTag));
    CHECK(notice.find("only a call to") == std::string::npos);
    CHECK(notice.find("no tool call runs in it") != std::string::npos);
    CHECK(requests[2].tool_choice.kind == llm::ToolChoiceKind::None);
    CHECK(result.final_text == "what I found");
}

// --- the nudge is cache-safe; only the yank changes the request ----------------

namespace {

// What a request sends besides its messages: everything a backend caches on.
void CheckSameRequestShape(const llm::ChatRequest& normal, const llm::ChatRequest& nudge) {
    REQUIRE(normal.tools.size() == nudge.tools.size());
    for (std::size_t i = 0; i < normal.tools.size(); ++i) {
        CHECK(normal.tools[i].name == nudge.tools[i].name);
        CHECK(normal.tools[i].description == nudge.tools[i].description);
        CHECK(normal.tools[i].input_schema == nudge.tools[i].input_schema);
        CHECK(normal.tools[i].strict == nudge.tools[i].strict);
    }
    CHECK(normal.tool_choice.kind == nudge.tool_choice.kind);
    CHECK(normal.tool_choice.tool_name == nudge.tool_choice.tool_name);
    CHECK(normal.parameters == nudge.parameters);
    CHECK(normal.system == nudge.system);
    CHECK(normal.model == nudge.model);
}

// Every block of a message, as what a backend serializes from it.
std::string BlocksOf(const llm::Message& message) {
    std::string out;
    for (const auto& block : message.content) {
        if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
            out += "text:" + text->text;
        } else if (const auto* use = std::get_if<llm::ToolUseBlock>(&block)) {
            out += "use:" + use->id + ":" + use->name + ":" + use->input.dump();
        } else if (const auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
            out += "result:" + result->tool_use_id + ":" + (result->is_error ? "1" : "0");
            for (const auto& part : result->content) out += ":" + std::get<llm::TextBlock>(part).text;
        } else if (const auto* thinking = std::get_if<llm::ThinkingBlock>(&block)) {
            out += "thinking:" + thinking->text;
        }
        out += "|";
    }
    return out;
}

// `later` only appends to `earlier`'s messages: each earlier message, block
// for block, is still there.
void CheckAppendsOnly(const llm::ChatRequest& earlier, const llm::ChatRequest& later) {
    REQUIRE(later.messages.size() > earlier.messages.size());
    for (std::size_t i = 0; i < earlier.messages.size(); ++i) {
        CHECK(later.messages[i].role == earlier.messages[i].role);
        CHECK(BlocksOf(later.messages[i]) == BlocksOf(earlier.messages[i]));
    }
}

}  // namespace

TEST_CASE("the last round's nudge sends a normal round's request; only the yank changes it",
          "[agent_loop][tool_choice][max_turns]") {
    agent::PresetToolChoice choice = agent::PresetToolChoice::Auto;
    SECTION("auto") {}
    SECTION("required") { choice = agent::PresetToolChoice::Required; }
    SECTION("final") { choice = agent::PresetToolChoice::Final; }
    const bool by_call = choice != agent::PresetToolChoice::Auto;
    Harness h;
    auto& read = h.AddTool("read");
    h.AddTool("grep");
    if (by_call) h.AddTool("submit").set_turn_result(nlohmann::json(1));
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "grep"));
    h.provider.PushResponse(ToolUseResponse("t2", "read"));  // the nudge: refused
    if (by_call) {
        h.provider.PushResponse(ToolUseResponse("t3", "submit"));
    } else {
        h.provider.PushResponse(TextResponse("what I found"));
    }
    agent::AgentPreset preset;
    preset.tool_choice = choice;
    preset.parameters = {{"thinking", {{"type", "adaptive"}}}, {"temperature", 0.3}};
    h.Build(preset, BoundedTo(3));

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.hit_max_turns);
    CHECK(read.calls.size() == 1);
    REQUIRE(h.provider.call_count() == 4);
    const auto& requests = h.provider.requests();
    // The nudge (requests[2]) is a normal round's request, the same as every
    // round before it: only the notice and the earlier round's results are
    // new, appended.
    CheckSameRequestShape(requests[0], requests[1]);
    CheckSameRequestShape(requests[1], requests[2]);
    CheckAppendsOnly(requests[0], requests[1]);
    CheckAppendsOnly(requests[1], requests[2]);
    CHECK(llm::TextOf(requests[2].messages.back()).starts_with(common::kFinalRoundTag));
    // The refusal only appends too; the yank is the one request that changes.
    CheckAppendsOnly(requests[2], requests[3]);
    const auto& refused = std::get<llm::ToolResultBlock>(requests[3].messages.back().content.at(0));
    CHECK(refused.is_error);
    CHECK(std::get<llm::TextBlock>(refused.content.at(0)).text.starts_with("Not run:"));
    if (by_call) {
        CHECK(OfferedTools(requests[3]) == std::vector<std::string>{"submit"});
        CHECK(requests[3].tool_choice.kind == llm::ToolChoiceKind::Required);
        CHECK(result.turn_result.has_value());
    } else {
        CHECK(requests[3].tools.size() == requests[2].tools.size());
        CHECK(requests[3].tool_choice.kind == llm::ToolChoiceKind::None);
        CHECK(result.final_text == "what I found");
    }
}

TEST_CASE("on Anthropic the nudge keeps thinking and tool_choice; the yank alone drops thinking",
          "[agent_loop][tool_choice][max_turns][anthropic_request]") {
    // A forced call goes without `thinking` there, and either change misses
    // the messages cache: neither may happen before the yank.
    Harness h;
    h.AddTool("read");
    h.AddTool("submit").set_turn_result(nlohmann::json(1));
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));
    h.provider.PushResponse(ToolUseResponse("t2", "read"));
    h.provider.PushResponse(ToolUseResponse("t3", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Final;
    preset.parameters = {{"thinking", {{"type", "adaptive"}}}};
    h.Build(preset, BoundedTo(3));

    h.loop->RunTurn(UserText("go"));

    REQUIRE(h.provider.call_count() == 4);
    const auto body = [&](std::size_t i) {
        llm::ChatRequest request = h.provider.requests()[i];
        if (!request.max_tokens) request.max_tokens = 64000;
        auto parsed = nlohmann::json::parse(
            provider_anthropic::BuildRequestBody(request, /*stream=*/false));
        parsed.erase("messages");
        return parsed;
    };
    const auto normal = body(1);
    const auto nudge = body(2);
    CHECK(normal.contains("thinking"));
    CHECK(nudge == normal);
    const auto yank = body(3);
    CHECK_FALSE(yank.contains("thinking"));
    CHECK(yank["tool_choice"]["type"] == "any");
}

TEST_CASE("an overflow on the second tier keeps it narrowed", "[agent_loop][tool_choice][compaction]") {
    // Final, so the demanded call on the resend is the loop's doing, not the
    // request builder's (which demands one on every required request).
    agent::PresetToolChoice choice = agent::PresetToolChoice::Final;
    SECTION("final") {}
    SECTION("required") { choice = agent::PresetToolChoice::Required; }
    Harness h;
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "grep"));
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 300000 tokens > 200000 maximum", 400));
    h.provider.PushResponse(ToolUseResponse("t2", "submit"));
    h.AddTool("read");
    h.AddTool("grep");
    h.AddTool("submit").set_turn_result(nlohmann::json(1));
    h.AddTool("fail").set_turn_failure("cannot");
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) {
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    agent::AgentPreset preset;
    preset.tool_choice = choice;
    preset.steps = 2;
    h.Build(preset, agent::LoopConfig{.auto_compact = true}, compactor);

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_result.has_value());
    CHECK(result.hit_max_turns);
    REQUIRE(h.provider.call_count() == 4);
    const auto& resent = h.provider.requests()[3];
    CHECK(ToolNames(h.provider.requests()[2]) == kEndingTools);
    CHECK(ToolNames(resent) == kEndingTools);
    CHECK(resent.tool_choice.kind == llm::ToolChoiceKind::Required);
    // The resend carries the compacted history, not the one that overflowed.
    REQUIRE(!resent.messages.empty());
    CHECK(llm::TextOf(resent.messages.front()) == "[summary]");
}

// --- preset tool_choice: required, a reply without a call -------------------

namespace {

llm::ChatResponse ThinkingOnlyResponse() {
    llm::ChatResponse response;
    response.content.push_back(llm::ThinkingBlock{"I should submit now", "", std::string("sig")});
    response.stop_reason = llm::StopReason::EndTurn;
    response.usage.input_tokens = 10;
    response.usage.output_tokens = 5;
    return response;
}

}  // namespace

TEST_CASE("tool_choice required: a reply with no call gets one reminder",
          "[agent_loop][tool_choice]") {
    // A backend may honour `required` loosely and end the reply in thinking
    // alone: without the reminder the turn ended with no result.
    Harness h;
    h.AddTool("read");
    h.AddTool("submit").set_turn_result(nlohmann::json{{"answer", 3}});
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ThinkingOnlyResponse());
    h.provider.PushResponse(ToolUseResponse("t1", "submit"));
    agent::AgentPreset preset;
    preset.tool_choice = agent::PresetToolChoice::Required;
    h.Build(preset);

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(result.turn_result.has_value());
    CHECK(*result.turn_result == nlohmann::json{{"answer", 3}});
    REQUIRE(h.provider.call_count() == 3);
    // The thinking-only reply is kept, then exactly one reminder follows it.
    const auto& messages = h.provider.requests()[2].messages;
    REQUIRE(messages.size() >= 2);
    CHECK(llm::TextOf(messages.back()).starts_with(common::kTurnEndTag));
    const auto& reply = messages[messages.size() - 2];
    CHECK(reply.role == llm::Role::Assistant);
    REQUIRE(!reply.content.empty());
    CHECK(std::holds_alternative<llm::ThinkingBlock>(reply.content.front()));
    CHECK(NoticeCount(messages, common::kTurnEndTag) == 1);
}

TEST_CASE("tool_choice required: the reminder is bounded", "[agent_loop][tool_choice]") {
    SECTION("a reminded request answered without a call ends the turn") {
        // A backend that ignores tool_choice must not loop.
        llm::ChatResponse second = TextResponse("still done");
        SECTION("in prose") {}
        SECTION("in thinking alone") { second = ThinkingOnlyResponse(); }
        Harness h;
        h.AddTool("submit").set_turn_result(nlohmann::json(1));
        h.provider.PushResponse(TextResponse("done"));
        h.provider.PushResponse(std::move(second));
        agent::AgentPreset preset;
        preset.tool_choice = agent::PresetToolChoice::Required;
        h.Build(preset);

        const auto result = h.loop->RunTurn(UserText("go"));

        CHECK(result.stop_reason == llm::StopReason::EndTurn);
        CHECK_FALSE(result.turn_result.has_value());
        REQUIRE(h.provider.call_count() == 2);
        CHECK(llm::TextOf(h.provider.requests()[1].messages.back())
                  .starts_with(common::kTurnEndTag));
        CHECK(NoticeCount(h.store.messages, common::kTurnEndTag) == 1);
    }
    SECTION("no reminder on the last round, which has no round after it") {
        // No tool here ends the turn, so the last round's second tier (its
        // own reminder) does not apply either.
        Harness h;
        h.AddTool("read");
        h.AddTool("submit");
        h.provider.PushResponse(ToolUseResponse("t0", "read"));
        h.provider.PushResponse(ThinkingOnlyResponse());
        agent::AgentPreset preset;
        preset.tool_choice = agent::PresetToolChoice::Required;
        preset.steps = 2;
        h.Build(preset, agent::LoopConfig{});

        const auto result = h.loop->RunTurn(UserText("go"));

        CHECK(result.hit_max_turns);
        CHECK_FALSE(result.turn_result.has_value());
        CHECK(h.provider.call_count() == 2);
        // The turn ends on the reply: no reminder left dangling after it.
        CHECK(NoticeCount(h.store.messages, common::kTurnEndTag) == 0);
        REQUIRE(!h.store.messages.empty());
        CHECK(h.store.messages.back().role == llm::Role::Assistant);
    }
}

TEST_CASE("a stop code is an id: a malformed one is dropped, the stop stands",
          "[agent_loop][round_gate][stop_code]") {
    CHECK(agent::IsValidStopCode("group_budget"));
    CHECK(agent::IsValidStopCode("repeated_round2"));
    CHECK_FALSE(agent::IsValidStopCode(""));
    CHECK_FALSE(agent::IsValidStopCode("Group-Budget"));
    CHECK_FALSE(agent::IsValidStopCode("budget reached: $5"));
    CHECK_FALSE(agent::IsValidStopCode(std::string(agent::kMaxStopCodeChars + 1, 'a')));

    class Prose final : public agent::RoundGate {
    public:
        std::optional<agent::RoundRefusal> Check(const agent::RoundGateRequest&) override {
            return agent::RoundRefusal{"no", "Not An Id"};
        }
    };
    agent::RoundGateRegistry gates(minimal::common::DefaultLogger());
    gates.SetAttribution("prose");
    gates.Register(std::make_shared<Prose>());
    gates.ClearAttribution();
    const std::vector<agent::RoundUsage> rounds;
    const nlohmann::json none;
    const auto refusal =
        gates.Check({"s", "", "s", 0, "m", {}, 1, 1, rounds, 0, std::nullopt, none}, nullptr);
    REQUIRE(refusal);
    CHECK(refusal->reason == "no");
    CHECK(refusal->code.empty());
}

TEST_CASE("a turn ended at its ceiling after the yank's calls reports a turn's end",
          "[agent_loop][max_turns]") {
    // The yank's call is not one that ends the turn: refused unrun, the round
    // is answered and the loop-top ceiling check ends the turn. No call is
    // pending, so the stop reason is not the last response's ToolUse.
    Harness h;
    auto& read = BuildNode(h, agent::PresetToolChoice::Final);
    h.provider.PushResponse(ToolUseResponse("t0", "read"));
    h.provider.PushResponse(ToolUseResponse("t1", "read"));  // the nudge's, refused
    h.provider.PushResponse(ToolUseResponse("t2", "read"));  // the yank's, refused

    const auto result = h.loop->RunTurn(UserText("go"));

    REQUIRE(h.provider.call_count() == 3);
    CHECK(read.calls.size() == 1);
    CHECK(result.hit_max_turns);
    CHECK(result.stop_reason == llm::StopReason::EndTurn);
}

namespace {

// A tool whose plugin code outside execute() throws: backgroundable(), read
// for the lifecycle event before the call runs.
class ThrowingBackgroundableTool : public FakeTool {
public:
    explicit ThrowingBackgroundableTool(bool parallel)
        : FakeTool("fragile"), parallel_(parallel) {}
    bool parallel_safe() const override { return parallel_; }
    bool backgroundable() const override { throw std::runtime_error("broken plugin"); }

private:
    bool parallel_;
};

}  // namespace

TEST_CASE("a call that fails outside its tool still leaves an error result in its slot",
          "[agent_loop][invariant]") {
    // Unanswered, the committed round would carry a tool_use with no
    // tool_result -- refused by every later request.
    for (const bool parallel : {true, false}) {
        INFO((parallel ? "pooled" : "serial"));
        Harness h;
        h.registry.Register(std::make_unique<ThrowingBackgroundableTool>(parallel));
        h.provider.PushResponse(ToolUseResponse("tu1", "fragile"));
        h.provider.PushResponse(TextResponse("done"));
        h.Build();

        agent::TurnResult result;
        REQUIRE_NOTHROW(result = h.loop->RunTurn(UserText("go")));

        CHECK(result.final_text == "done");
        const llm::ToolResultBlock* answer = nullptr;
        for (const auto& message : h.store.messages) {
            for (const auto& block : message.content) {
                if (const auto* r = std::get_if<llm::ToolResultBlock>(&block)) answer = r;
            }
        }
        REQUIRE(answer != nullptr);
        CHECK(answer->tool_use_id == "tu1");
        CHECK(answer->is_error);
    }
}

namespace {

// parallel_safe() throwing: read in the gate phase, before any call runs.
class ThrowingParallelSafeTool : public FakeTool {
public:
    ThrowingParallelSafeTool() : FakeTool("fragile") {}
    bool parallel_safe() const override { throw std::runtime_error("broken plugin"); }
};

}  // namespace

TEST_CASE("a tool whose parallel_safe() throws runs serially instead of failing the turn",
          "[agent_loop][invariant][regression]") {
    // The gate phase read it unguarded: the throw unwound out of the round,
    // the assistant's tool_use left unanswered.
    Harness h;
    auto owned = std::make_unique<ThrowingParallelSafeTool>();
    auto* fragile = owned.get();
    h.registry.Register(std::move(owned));
    h.provider.PushResponse(ToolUseResponse("tu1", "fragile"));
    h.provider.PushResponse(TextResponse("done"));
    h.Build();

    agent::TurnResult result;
    REQUIRE_NOTHROW(result = h.loop->RunTurn(UserText("go")));
    CHECK(result.final_text == "done");
    CHECK(fragile->calls.size() == 1);
}

TEST_CASE("an elision in place of a fold does not stop the overflow rescue",
          "[agent_loop][compaction]") {
    // No safe boundary (call_1 is never answered), so each compaction elides
    // the largest tool result instead of folding. The trigger's compaction
    // elides the first; the provider still refuses the request as too large,
    // and the rescue must elide the next one and resend -- not be latched off
    // as a failed compaction, nor skip the resend because nothing folded.
    Harness h;
    llm::ToolUseBlock use;
    use.id = "call_1";
    use.name = "read";
    use.input = nlohmann::json::object();
    llm::ToolResultBlock big;
    big.tool_use_id = "unrelated-1";
    big.content = {llm::TextBlock{std::string(6000, 'x')}};
    llm::ToolResultBlock bigger;
    bigger.tool_use_id = "unrelated-2";
    bigger.content = {llm::TextBlock{std::string(9000, 'y')}};
    auto compactor = [](std::span<const llm::Message>, llm::LlmProvider&,
                        const agent::CompactionRequest&) -> std::optional<agent::CompactionResult> {
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    h.provider.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError,
                                       "prompt is too long: 300000 tokens > 200000 maximum", 400));
    h.provider.PushResponse(TextResponse("done"));
    h.Build({}, agent::LoopConfig{.auto_compact = true, .compaction_trigger = FixedTrigger(10)},
            compactor,
            agent::ResumeSeed{.history = {llm::Message{llm::Role::Assistant, {use}},
                                          llm::Message{llm::Role::User, {big, bigger}}}});

    agent::TurnResult result;
    REQUIRE_NOTHROW(result = h.loop->RunTurn(UserText("go")));

    CHECK(result.final_text == "done");
    REQUIRE(h.provider.call_count() == 2);
    // Both results were elided by the time the request was resent.
    for (const auto& block : h.provider.requests()[1].messages[1].content) {
        const auto& elided = std::get<llm::ToolResultBlock>(block);
        CHECK(std::get<llm::TextBlock>(elided.content.at(0)).text.size() < 6000);
    }
}

TEST_CASE("compaction_model: a model on the session's own provider entry still fits its window",
          "[agent_loop][compaction][compaction_model]") {
    // Provider instances are shared per providers.json entry, so the
    // compaction model may be served by the very instance the session uses.
    // Its window is still its own: the summarizer's output cap must fit it.
    Harness h;
    h.AddTool("read");
    agent::LoopConfig config{.auto_compact = true, .compaction_trigger = FixedTrigger(12)};
    config.compaction_model = agent::LoopConfig::CompactionModel{
        std::shared_ptr<llm::LlmProvider>(&h.provider, [](llm::LlmProvider*) {}), "small-model"};
    config.compaction_model->max_tokens = 64000;
    config.compaction_model->context_window_tokens = 20000;

    h.provider.PushResponse(ToolUseResponse("tu1", "read"));
    h.provider.PushResponse(TextResponse("TINY SUMMARY"));  // the compaction, iteration 2
    h.provider.PushResponse(SmallTextResponse("done"));
    agent::AgentPreset preset;
    preset.compression_prompt = "DEFAULT PROMPT";
    h.Build(std::move(preset), config, &agent::compact_messages);
    h.loop->RunTurn(UserText("go"));

    const llm::ChatRequest* summary_request = nullptr;
    for (const auto& request : h.provider.requests()) {
        if (request.model == "small-model") summary_request = &request;
    }
    REQUIRE(summary_request != nullptr);
    REQUIRE(summary_request->max_tokens.has_value());
    CHECK(*summary_request->max_tokens < 20000);
}

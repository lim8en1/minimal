#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "fakes.hpp"
#include "minimal/agent/agent_loop.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "token_counters.hpp"

using namespace minimal;
using namespace minimal::testing;
using namespace std::chrono_literals;

// The per-turn model fallback (AgentLoop::StreamWithFallback): the turn's
// model fails past its retries, or is unavailable, and the turn moves down
// the fallback list for its remaining rounds.

namespace {

// A loop on "main/m" whose fallback models are scripted fakes, resolved the
// way Session's resolve_fallback does: the base preset with the model
// applied. Members are declared in destruction-safe order: the loop refers
// to the others, so it is destroyed first.
struct FallbackHarness {
    TempDir project;
    FakeLlmProvider main;
    // The fallback models the resolver knows, by "<provider>/<model>".
    std::map<std::string, std::unique_ptr<FakeLlmProvider>> models;
    // Per ref: the wire model it resolves to (default: its model half) and
    // its window (default: none declared).
    std::map<std::string, std::string> wire_names;
    std::map<std::string, std::int64_t> windows;
    tools::ToolRegistry registry;
    AlwaysAllowPermissionChecker checker;
    InMemoryHistoryStore store;
    std::unique_ptr<tools::ToolExecutor> executor;
    // What the settings list holds; `wire_settings` false leaves the
    // callback unset (no settings list at all).
    std::vector<common::ModelRef> settings_list;
    bool wire_settings = true;
    // Observed: each ref the loop asked to resolve, the base preset's key it
    // resolved against, and the notices.
    std::vector<std::string> resolved;
    std::vector<std::string> resolved_bases;
    std::vector<agent::ProviderFallback> fallbacks;
    std::vector<agent::ProviderRetry> retries;
    std::function<void(const agent::ProviderFallback&)> on_fallback;
    std::atomic<bool> cancel_flag{false};
    // What a test's config.compaction_strategy names; outlives the loop.
    agent::CompactionStrategyRegistry strategies;
    std::unique_ptr<agent::AgentLoop> loop;

    FakeLlmProvider& Model(const std::string& ref) {
        auto& slot = models[ref];
        if (!slot) slot = std::make_unique<FakeLlmProvider>();
        return *slot;
    }

    static agent::LoopConfig Config(int max_retries = 1) {
        agent::LoopConfig config;
        config.max_retries = max_retries;
        config.retry_base_delay = 0ms;
        config.token_counters = &testing::EstimateTokenCounters();
        return config;
    }

    static agent::AgentPreset MainPreset() {
        agent::AgentPreset preset;
        preset.key = "main-agent";
        preset.model_ref = common::ModelRef{"main", "m"};
        preset.provider.model_name = "m";
        return preset;
    }

    void Build(agent::AgentPreset preset = MainPreset(), agent::LoopConfig config = Config(),
               agent::Compactor compactor = {}, agent::ResumeSeed seed = {}) {
        preset.tools = registry.PermissionKeys();
        preset.permission_mode = AllowAllPolicy(registry);
        executor = std::make_unique<tools::ToolExecutor>(
            registry, checker, AllowAllPolicy(registry), tools::PermissionModels{},
            tools::PermissionRunMode::Normal);
        agent::SessionContext session{common::DefaultLogger()};
        session.session_id = "s1";
        session.project_root = project.path();
        session.retry_sink = [this](const agent::ProviderRetry& retry) { retries.push_back(retry); };
        session.fallback_sink = [this](const agent::ProviderFallback& fallback) {
            fallbacks.push_back(fallback);
            if (on_fallback) on_fallback(fallback);
        };
        if (wire_settings) {
            session.fallback_models = [this] { return settings_list; };
        }
        session.resolve_fallback = [this](const agent::AgentPreset& base,
                                          const common::ModelRef& ref) {
            resolved.push_back(ref.str());
            resolved_bases.push_back(base.key);
            const auto it = models.find(ref.str());
            if (it == models.end()) {
                std::string why = "unknown model ";
                why += ref.str();
                throw std::runtime_error(why);
            }
            agent::FallbackTarget target;
            target.preset = base;
            target.preset.model_ref = ref;
            const auto wire = wire_names.find(ref.str());
            target.preset.provider.model_name = wire != wire_names.end() ? wire->second : ref.model;
            const auto window = windows.find(ref.str());
            target.preset.context_window_tokens =
                window != windows.end() ? std::optional<std::int64_t>(window->second)
                                        : std::nullopt;
            // Non-owning: the harness owns the fakes.
            target.provider =
                std::shared_ptr<llm::LlmProvider>(it->second.get(), [](llm::LlmProvider*) {});
            return target;
        };
        loop = std::make_unique<agent::AgentLoop>(
            main, *executor, registry, store, std::move(preset), config, std::move(session),
            [this] { return cancel_flag.load(); }, std::function<bool()>{},
            [](const llm::StreamEvent&) { return true; }, std::move(compactor), std::move(seed),
            std::string{}, &strategies);
    }
};

llm::LlmError Failure(llm::LlmErrorCategory category, const std::string& message = "down",
                      std::optional<int> status = std::nullopt) {
    return llm::LlmError(category, message, status);
}

// `count` failures of `category` on `provider`.
void Fail(FakeLlmProvider& provider, llm::LlmErrorCategory category, int count,
          const std::string& message = "down") {
    for (int i = 0; i < count; ++i) provider.PushError(Failure(category, message));
}

const char* CategoryName(llm::LlmErrorCategory category) {
    switch (category) {
        case llm::LlmErrorCategory::Transport: return "transport";
        case llm::LlmErrorCategory::RateLimit: return "rate limit";
        case llm::LlmErrorCategory::ServerError: return "server error";
        case llm::LlmErrorCategory::AuthError: return "auth";
        case llm::LlmErrorCategory::RequestError: return "request";
        case llm::LlmErrorCategory::ParseError: return "parse";
        case llm::LlmErrorCategory::ModelUnavailable: return "model unavailable";
    }
    return "?";
}

}  // namespace

TEST_CASE("a retryable failure falls back after the whole retry budget", "[agent_loop][fallback]") {
    for (const auto category : {llm::LlmErrorCategory::Transport, llm::LlmErrorCategory::RateLimit,
                                llm::LlmErrorCategory::ServerError}) {
        INFO(CategoryName(category));
        FallbackHarness h;
        h.settings_list = {{"fb", "one"}};
        Fail(h.main, category, 3);  // max_retries 2: three attempts
        h.Model("fb/one").PushResponse(TextResponse("from the fallback"));
        h.Build(FallbackHarness::MainPreset(), FallbackHarness::Config(2));

        const auto result = h.loop->RunTurn(UserText("hi"));

        CHECK(h.main.call_count() == 3);
        CHECK(h.Model("fb/one").call_count() == 1);
        CHECK(h.retries.size() == 2);
        CHECK(result.stop_reason == llm::StopReason::EndTurn);
        CHECK(result.final_text == "from the fallback");
        CHECK(result.fallback_model == "fb/one");
        CHECK(result.model == "one");
        CHECK(result.provider.name == "fb");
        // The request went out on the fallback's wire model.
        CHECK(h.Model("fb/one").requests().front().model == "one");
    }
}

TEST_CASE("a model that is unavailable falls back at once", "[agent_loop][fallback]") {
    FallbackHarness h;
    h.settings_list = {{"fb", "one"}};
    h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable, "no such model", 404));
    h.Model("fb/one").PushResponse(TextResponse("ok"));
    h.Build(FallbackHarness::MainPreset(), FallbackHarness::Config(5));

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(h.main.call_count() == 1);  // not retried
    CHECK(h.retries.empty());
    CHECK(result.final_text == "ok");
    // The notice: why, from which model, to which, and where the next turn goes.
    REQUIRE(h.fallbacks.size() == 1);
    const auto& notice = h.fallbacks.front();
    CHECK(notice.category == llm::LlmErrorCategory::ModelUnavailable);
    CHECK(notice.message == "no such model");
    CHECK(notice.http_status == 404);
    CHECK(notice.from_model == "main/m");
    CHECK(notice.to_model == "fb/one");
    CHECK(notice.session_model == "main/m");
    CHECK(notice.index == 1);
    CHECK(notice.count == 1);
}

TEST_CASE("a failure another model would not get past never falls back",
          "[agent_loop][fallback]") {
    for (const auto category : {llm::LlmErrorCategory::AuthError,
                                llm::LlmErrorCategory::RequestError,
                                llm::LlmErrorCategory::ParseError}) {
        INFO(CategoryName(category));
        FallbackHarness h;
        h.settings_list = {{"fb", "one"}};
        h.main.PushError(Failure(category));
        h.Model("fb/one").PushResponse(TextResponse("never"));
        h.Build();

        CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
        CHECK(h.resolved.empty());
        CHECK(h.Model("fb/one").call_count() == 0);
        CHECK(h.fallbacks.empty());
    }

    SECTION("a context overflow compacts or fails, never falls back") {
        FallbackHarness h;
        h.settings_list = {{"fb", "one"}};
        h.main.PushError(Failure(llm::LlmErrorCategory::RequestError,
                                 "This model's maximum context length is 8192 tokens", 400));
        h.Model("fb/one").PushResponse(TextResponse("never"));
        h.Build();

        CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
        CHECK(h.resolved.empty());
    }
}

TEST_CASE("a retry that succeeds never falls back", "[agent_loop][fallback]") {
    FallbackHarness h;
    h.settings_list = {{"fb", "one"}};
    h.main.PushError(Failure(llm::LlmErrorCategory::ServerError));
    h.main.PushResponse(TextResponse("recovered"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(result.final_text == "recovered");
    CHECK(result.fallback_model.empty());
    CHECK(h.resolved.empty());
}

TEST_CASE("a failing fallback moves on to the next one", "[agent_loop][fallback]") {
    FallbackHarness h;
    h.settings_list = {{"fb", "one"}, {"fb", "two"}};
    h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
    // Any failure makes a fallback unusable, an auth error included.
    h.Model("fb/one").PushError(Failure(llm::LlmErrorCategory::AuthError, "bad key", 401));
    h.Model("fb/two").PushResponse(TextResponse("second"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("hi"));

    CHECK(result.final_text == "second");
    CHECK(result.fallback_model == "fb/two");
    REQUIRE(h.fallbacks.size() == 2);
    CHECK(h.fallbacks[0].to_model == "fb/one");
    CHECK(h.fallbacks[1].from_model == "fb/one");
    CHECK(h.fallbacks[1].to_model == "fb/two");
    CHECK(h.fallbacks[1].category == llm::LlmErrorCategory::AuthError);
    CHECK(h.fallbacks[1].index == 2);
    CHECK(h.fallbacks[1].count == 2);
    // The session's model is still what the next turn tries.
    CHECK(h.fallbacks[1].session_model == "main/m");
}

TEST_CASE("when every model fails the turn fails with its own model's error",
          "[agent_loop][fallback]") {
    FallbackHarness h;
    h.settings_list = {{"fb", "one"}, {"fb", "two"}};
    Fail(h.main, llm::LlmErrorCategory::ServerError, 2, "overloaded");
    h.Model("fb/one").PushError(Failure(llm::LlmErrorCategory::AuthError, "bad key"));
    h.Model("fb/two").PushError(Failure(llm::LlmErrorCategory::ModelUnavailable, "gone"));
    h.Build();

    try {
        (void)h.loop->RunTurn(UserText("hi"));
        FAIL("the turn should have failed");
    } catch (const llm::LlmError& error) {
        // The main model's category -- and with it the turn error's
        // transience -- not the last fallback's.
        CHECK(error.category() == llm::LlmErrorCategory::ServerError);
        CHECK(error.is_retryable());
        const std::string message = error.what();
        CHECK(message.find("overloaded") == 0);
        CHECK(message.find("fallback models tried: fb/one, fb/two") != std::string::npos);
    }
    // What the failed turn billed: a floor, under the last model it sent to,
    // and its turn says a fallback ran.
    const auto billed = h.loop->TakeFailedTurn();
    CHECK_FALSE(billed.turn_usage_fully_reported);
    CHECK(billed.model == "two");
    CHECK(billed.fallback_model == "fb/two");
}

TEST_CASE("fallback entries that cannot take the turn are skipped", "[agent_loop][fallback]") {
    agent::RoundGateRegistry gates(common::DefaultLogger());

    // Refuses any request aimed at the wire model "gated".
    class ModelGate final : public agent::RoundGate {
    public:
        std::optional<agent::RoundRefusal> Check(const agent::RoundGateRequest& request) override {
            if (request.model == "gated") return agent::RoundRefusal{"over budget", "budget"};
            return std::nullopt;
        }
    };
    gates.SetAttribution("budget");
    gates.Register(std::make_shared<ModelGate>());
    gates.ClearAttribution();

    FallbackHarness h;
    h.settings_list = {
        {"main", "m"},         // the failing model itself
        {"main", "m@high"},    // a variant of it: same backend, same outage
        {"nope", "x"},         // resolves to nothing
        {"fb", "small"},       // its window cannot hold the context
        {"fb", "gated"},       // a round gate refuses it
        {"fb", "ok"},
    };
    h.Model("main/m");
    h.Model("main/m@high");
    h.wire_names["main/m@high"] = "m";
    h.Model("fb/small");
    h.windows["fb/small"] = 2000;
    h.Model("fb/gated");
    h.Model("fb/ok").PushResponse(TextResponse("ok"));
    h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
    auto config = FallbackHarness::Config();
    config.round_gates = &gates;
    h.Build(FallbackHarness::MainPreset(), config);

    const auto result = h.loop->RunTurn(UserText(std::string(8000, 'x')));  // ~2000 tokens

    CHECK(result.final_text == "ok");
    CHECK(result.fallback_model == "fb/ok");
    CHECK(h.Model("main/m").call_count() == 0);
    CHECK(h.Model("main/m@high").call_count() == 0);
    CHECK(h.Model("fb/small").call_count() == 0);
    CHECK(h.Model("fb/gated").call_count() == 0);
    // One notice: only the fallback that took the turn is announced.
    REQUIRE(h.fallbacks.size() == 1);
    CHECK(h.fallbacks[0].index == 6);
    CHECK(h.fallbacks[0].count == 6);
    // The gate refusal put the turn back on its own preset before moving on:
    // the fallback that answered was asked for its own model, not the
    // refused one's.
    REQUIRE(h.Model("fb/ok").requests().size() == 1);
    CHECK(h.Model("fb/ok").requests()[0].model == "ok");
    CHECK(h.loop->preset().model_ref.str() == "main/m");
}

TEST_CASE("a fallback lasts for its turn only", "[agent_loop][fallback]") {
    SECTION("after a turn it served") {
        FallbackHarness h;
        h.settings_list = {{"fb", "one"}};
        h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
        h.Model("fb/one").PushResponse(TextResponse("fallback"));
        h.main.PushResponse(TextResponse("main again"));
        h.Build();

        (void)h.loop->RunTurn(UserText("one"));
        CHECK(h.loop->preset().model_ref.str() == "main/m");
        const auto second = h.loop->RunTurn(UserText("two"));

        CHECK(second.final_text == "main again");
        CHECK(second.fallback_model.empty());
        CHECK(h.main.call_count() == 2);
        CHECK(h.Model("fb/one").call_count() == 1);
    }

    SECTION("after a turn that failed on every model") {
        FallbackHarness h;
        h.settings_list = {{"fb", "one"}};
        h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
        h.Model("fb/one").PushError(Failure(llm::LlmErrorCategory::ServerError));
        h.Model("fb/one").PushError(Failure(llm::LlmErrorCategory::ServerError));
        h.main.PushResponse(TextResponse("main again"));
        h.Build();

        CHECK_THROWS_AS(h.loop->RunTurn(UserText("one")), llm::LlmError);
        CHECK(h.loop->preset().model_ref.str() == "main/m");
        CHECK(h.loop->RunTurn(UserText("two")).final_text == "main again");
    }

    SECTION("after a cancel during the fallback, which tries no further model") {
        FallbackHarness h;
        h.settings_list = {{"fb", "one"}, {"fb", "two"}};
        h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
        // The user cancels as the first fallback takes over; it fails, and
        // the cancel stops the walk before the next one.
        h.on_fallback = [&h](const agent::ProviderFallback&) { h.cancel_flag = true; };
        h.Model("fb/one").PushError(Failure(llm::LlmErrorCategory::RequestError, "refused"));
        h.Model("fb/two").PushResponse(TextResponse("never"));
        h.main.PushResponse(TextResponse("main again"));
        h.Build();

        const auto result = h.loop->RunTurn(UserText("one"));

        CHECK(result.stop_reason == llm::StopReason::Cancelled);
        CHECK(h.Model("fb/two").call_count() == 0);
        CHECK(h.loop->preset().model_ref.str() == "main/m");
        h.cancel_flag = false;
        h.on_fallback = nullptr;
        CHECK(h.loop->RunTurn(UserText("two")).final_text == "main again");
    }
}

TEST_CASE("a switch mid-turn keeps the fallback and bills each model apart",
          "[agent_loop][fallback]") {
    FallbackHarness h;
    h.registry.Register(std::make_unique<FakeTool>("read"));
    h.settings_list = {{"fb", "one"}};
    // Rounds 1 and 2 on the main model; it fails at round 3.
    h.main.PushResponse(ToolUseResponse("tu1", "read"));
    h.main.PushResponse(ToolUseResponse("tu2", "read"));
    h.main.PushError(Failure(llm::LlmErrorCategory::ServerError));
    h.main.PushError(Failure(llm::LlmErrorCategory::ServerError));
    // The fallback takes round 3 and stays for round 4: the main model is
    // not asked again this turn.
    h.Model("fb/one").PushResponse(ToolUseResponse("tu3", "read"));
    h.Model("fb/one").PushResponse(TextResponse("done"));
    h.Build();

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.final_text == "done");
    CHECK(h.main.call_count() == 4);
    CHECK(h.Model("fb/one").call_count() == 2);
    CHECK(result.provider_calls == 4);
    // ToolUseResponse and TextResponse each report 10 in / 5 out.
    REQUIRE(result.usage_by_model.size() == 2);
    CHECK(result.usage_by_model[0].model == "m");
    CHECK(result.usage_by_model[0].provider.name == "main");
    CHECK(result.usage_by_model[0].usage.input_tokens == 20);
    CHECK(result.usage_by_model[0].fully_reported);
    CHECK(result.usage_by_model[1].model == "one");
    CHECK(result.usage_by_model[1].provider.name == "fb");
    CHECK(result.usage_by_model[1].usage.input_tokens == 20);
    CHECK(result.turn_usage.input_tokens == 40);
    // The rows the fallback wrote say so.
    CHECK(h.store.attributions.back().model == "fb/one");
}

TEST_CASE("a preset's own fallback list replaces the settings list", "[agent_loop][fallback]") {
    SECTION("a list") {
        FallbackHarness h;
        h.settings_list = {{"fb", "settings"}};
        h.Model("fb/settings").PushResponse(TextResponse("never"));
        h.Model("fb/preset").PushResponse(TextResponse("the preset's"));
        h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
        auto preset = FallbackHarness::MainPreset();
        preset.fallback_models = std::vector<common::ModelRef>{{"fb", "preset"}};
        h.Build(std::move(preset));

        CHECK(h.loop->RunTurn(UserText("hi")).final_text == "the preset's");
        CHECK(h.resolved == std::vector<std::string>{"fb/preset"});
    }

    SECTION("[] turns fallback off") {
        FallbackHarness h;
        h.settings_list = {{"fb", "settings"}};
        h.Model("fb/settings").PushResponse(TextResponse("never"));
        h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable, "gone"));
        auto preset = FallbackHarness::MainPreset();
        preset.fallback_models = std::vector<common::ModelRef>{};
        h.Build(std::move(preset));

        try {
            (void)h.loop->RunTurn(UserText("hi"));
            FAIL("the turn should have failed");
        } catch (const llm::LlmError& error) {
            CHECK(std::string(error.what()) == "gone");
        }
        CHECK(h.resolved.empty());
    }

    SECTION("no list anywhere fails the turn as before") {
        FallbackHarness h;
        h.wire_settings = false;
        h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable, "gone"));
        h.Build();

        CHECK_THROWS_AS(h.loop->RunTurn(UserText("hi")), llm::LlmError);
        CHECK(h.resolved.empty());
    }
}

TEST_CASE("a fallback resolves against the preset the turn runs under and restores it",
          "[agent_loop][fallback]") {
    // A per-turn --agent borrow sets the loop's preset before the turn
    // (TurnBorrow); the fallback keeps that preset's prompt and policies,
    // and the turn's end restores it, for the borrow's own restore to undo.
    FallbackHarness h;
    h.settings_list = {{"fb", "one"}};
    h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
    h.Model("fb/one").PushResponse(TextResponse("ok"));
    h.Build();
    auto borrowed = FallbackHarness::MainPreset();
    borrowed.key = "borrowed-agent";
    borrowed.system_prompt = "the borrowed prompt";
    borrowed.tools = h.registry.PermissionKeys();
    borrowed.permission_mode = AllowAllPolicy(h.registry);
    h.loop->SetPreset(borrowed);

    (void)h.loop->RunTurn(UserText("hi"));

    CHECK(h.resolved_bases == std::vector<std::string>{"borrowed-agent"});
    REQUIRE(h.Model("fb/one").requests().size() == 1);
    CHECK(h.Model("fb/one").requests().front().system.value_or("").find("the borrowed prompt") !=
          std::string::npos);
    CHECK(h.loop->preset().key == "borrowed-agent");
    CHECK(h.loop->preset().model_ref.str() == "main/m");
}

TEST_CASE("a compaction during a fallback drops thinking the session's provider binds",
          "[agent_loop][fallback][compaction]") {
    // The fallback (a chat-completions backend) would keep the thinking
    // through the fold; the session's own provider gets the history back
    // next turn, and refuses thinking replayed against a changed prefix.
    FallbackHarness h;
    h.registry.Register(std::make_unique<FakeTool>("read"));
    h.main.binds_thinking = true;
    h.settings_list = {{"fb", "one"}};
    h.main.PushError(Failure(llm::LlmErrorCategory::ModelUnavailable));
    // Round 1 on the fallback reports a context past the trigger, so round
    // 2's compaction runs while the fallback serves the turn.
    llm::ChatResponse big = ToolUseResponse("tu1", "read");
    big.usage.input_tokens = 50'000;
    h.Model("fb/one").PushResponse(big);
    h.Model("fb/one").PushResponse(TextResponse("done"));
    auto config = FallbackHarness::Config();
    config.compaction_trigger.kind = config::CompactionTriggerSettings::Kind::FixedTokens;
    config.compaction_trigger.tokens = 10'000;
    agent::CompactionStrategy cut_two;
    cut_two.cut_selector = [](const std::vector<llm::Message>&, std::int64_t,
                             const agent::MessageTokenCount&) {
        return std::size_t{2};
    };
    cut_two.summarize = agent::compact_messages;
    REQUIRE(h.strategies.Register("test-cut", std::move(cut_two)));
    config.compaction_strategy = "test-cut";
    int compactions = 0;
    agent::Compactor compactor = [&compactions](std::span<const llm::Message>, llm::LlmProvider&,
                                                const agent::CompactionRequest&)
        -> std::optional<agent::CompactionResult> {
        ++compactions;
        return agent::CompactionResult{UserText("[summary]"), 0};
    };
    const llm::Message thought{llm::Role::Assistant,
                               {llm::ThinkingBlock{"reasoning", "", std::string("sig")},
                                llm::TextBlock{"answer"}}};
    h.Build(FallbackHarness::MainPreset(), config, std::move(compactor),
            agent::ResumeSeed{.history = {UserText("q1"), thought, UserText("q2"), thought}});

    const auto result = h.loop->RunTurn(UserText("go"));

    CHECK(result.final_text == "done");
    REQUIRE(compactions == 1);
    for (const auto& message : h.loop->history()) {
        for (const auto& block : message.content) {
            CHECK_FALSE(std::holds_alternative<llm::ThinkingBlock>(block));
        }
    }
}

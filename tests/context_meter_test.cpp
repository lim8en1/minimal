// The context meter: the chain of token counters (the model's, the default,
// then nothing), the fallback along it on a counter that cannot count, throws
// or overruns its budget, the backoff, and the per-message cache that counts
// each message once.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/agent/context_meter.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/llm/token_counter.hpp"

using namespace minimal;

namespace {

using Clock = std::chrono::steady_clock;

llm::Message UserText(std::string text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(text)}}};
}

// What a fake counter does with each count.
enum class Behavior { kCount, kCannot, kThrow, kSlow };

// Counts 1 token per byte of text (system and messages) plus 10 per tool, or
// misbehaves as told. Records every call.
class FakeCounter final : public llm::TokenCounter {
public:
    FakeCounter(llm::CountBasis basis, Behavior behavior_in, Clock::time_point* now = nullptr)
        : behavior(behavior_in), basis_(basis), now_(now) {}

    llm::CountBasis Basis() const override { return basis_; }
    std::optional<std::int64_t> Count(const llm::TokenCountInput& input) const override {
        ++calls;
        last_backend = std::string(input.backend);
        last_model = input.connection.model_name;
        last_messages = input.messages.size();
        switch (behavior) {
            case Behavior::kCannot:
                return std::nullopt;
            case Behavior::kThrow:
                throw std::runtime_error("counting server down");
            case Behavior::kSlow:
                // The budget runs out while it counts: the clock the meter
                // reads moves past the deadline it was handed.
                *now_ = input.deadline + std::chrono::milliseconds(1);
                return 1;
            case Behavior::kCount:
                break;
        }
        std::int64_t total = input.system ? static_cast<std::int64_t>(input.system->size()) : 0;
        total += 10 * static_cast<std::int64_t>(input.tools.size());
        for (const auto& message : input.messages) {
            total += static_cast<std::int64_t>(llm::TextOf(message).size());
        }
        // Cannot count messages, only the fixed part.
        if (fixed_only && !input.messages.empty()) return std::nullopt;
        return total * scale;
    }

    Behavior behavior;
    std::int64_t scale = 1;  // another tokenizer: the same text, other counts
    bool fixed_only = false;
    mutable int calls = 0;
    mutable std::string last_backend;
    mutable std::string last_model;
    mutable std::size_t last_messages = 0;

private:
    llm::CountBasis basis_;
    Clock::time_point* now_;
};

// A meter over a working set, a model and a registry, with a clock the test
// moves by hand.
struct Rig {
    testing::InMemoryHistoryStore store;
    agent::WorkingHistory working{store, {}, std::nullopt, false};
    llm::TokenCounterRegistry counters;
    agent::LoopConfig config;
    agent::SessionContext session{common::DefaultLogger()};
    std::string backend = "openai";
    llm::ProviderConfig connection;
    nlohmann::json parameters = nlohmann::json::object();
    std::optional<std::string> model_counter;
    Clock::time_point now = Clock::time_point{} + std::chrono::hours(1);
    std::optional<std::string> system = std::string("sys");
    std::vector<llm::ToolDefinition> tools{llm::ToolDefinition{"t", "d", {}}};
    std::unique_ptr<agent::ContextMeter> meter;

    Rig() {
        connection.model_name = "m1";
        session.session_id = "s1";
        config.token_counters = &counters;
        config.token_counter = "default";
    }

    std::shared_ptr<FakeCounter> Add(const std::string& name, llm::CountBasis basis,
                                     Behavior behavior = Behavior::kCount) {
        auto counter = std::make_shared<FakeCounter>(basis, behavior, &now);
        counters.Register(name, counter);
        return counter;
    }

    agent::ContextMeter& Meter() {
        if (!meter) {
            meter = std::make_unique<agent::ContextMeter>(
                agent::CountedModel{backend, connection, parameters, model_counter}, config, session, working,
                std::function<bool()>{}, [this] { return now; });
        }
        return *meter;
    }

    void Append(std::string text) {
        working.Append(UserText(std::move(text)), std::nullopt, session::MessageAttribution{});
    }

    std::optional<std::int64_t> Request() {
        return Meter().RequestTokens(agent::FixedPart{system, tools, 1});
    }
};

}  // namespace

TEST_CASE("the meter counts with the default counter when the model names none",
          "[context_meter][tokens]") {
    Rig rig;
    auto fallback = rig.Add("default", llm::CountBasis::Additive);
    rig.Append("hello");  // 5
    rig.Append("abc");    // 3
    // system 3 + one tool 10 + history 8
    CHECK(rig.Request() == 21);
    CHECK(rig.Meter().HistoryTokens() == 8);
    CHECK(rig.Meter().FixedTokens(agent::FixedPart{rig.system, rig.tools, 1}) == 13);
    CHECK(rig.Meter().MessageTokens(1) == 3);
    CHECK(rig.Meter().MessageTokens(2) == std::nullopt);
    // Asked about the model in use.
    CHECK(fallback->last_backend == "openai");
    CHECK(fallback->last_model == "m1");
}

TEST_CASE("the model's own counter goes first, the default after it", "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::Additive, Behavior::kCannot);
    auto fallback = rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    rig.Append("hello");

    // The model's counter cannot count this: the default does, and that is
    // not a failure (nothing is logged, nothing backs off).
    testing::LogCapture capture;
    CHECK(rig.Meter().HistoryTokens() == 5);
    CHECK(own->calls == 1);
    CHECK(fallback->calls == 1);
    CHECK(capture.Count("failed") == 0);

    own->behavior = Behavior::kCount;
    rig.Append("abc");
    // The cache holds the default's counts; the first counter that counts
    // every message is the model's again, so it starts over with it.
    CHECK(rig.Meter().HistoryTokens() == 8);
    CHECK(own->calls == 3);
}

TEST_CASE("a model naming no counter counts nothing, whatever the default",
          "[context_meter][tokens]") {
    Rig rig;
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "";
    rig.Append("hello");
    CHECK_FALSE(rig.Meter().HasCounter());
    CHECK(rig.Request() == std::nullopt);
    CHECK(rig.Meter().HistoryTokens() == std::nullopt);
    CHECK(rig.Meter().CountMessages(rig.working.messages()) == std::nullopt);
}

TEST_CASE("with no counter at all every figure is unknown", "[context_meter][tokens]") {
    SECTION("the default is \"\"") {
        Rig rig;
        rig.Add("default", llm::CountBasis::Additive);
        rig.config.token_counter = "";
        rig.Append("hello");
        CHECK(rig.Request() == std::nullopt);
    }
    SECTION("no registry") {
        Rig rig;
        rig.config.token_counters = nullptr;
        rig.Append("hello");
        CHECK_FALSE(rig.Meter().HasCounter());
        CHECK(rig.Request() == std::nullopt);
    }
    SECTION("the named counter is not registered: warned once, then skipped") {
        Rig rig;
        rig.config.token_counter = "estimate";
        rig.Add("other", llm::CountBasis::Additive);
        rig.Append("hello");
        testing::LogCapture capture;
        CHECK(rig.Request() == std::nullopt);
        CHECK(rig.Request() == std::nullopt);
        CHECK(capture.Count("token counter 'estimate' is not registered (loaded: other)") == 1);
    }
}

TEST_CASE("a throwing counter hands the count on, is logged once, and backs off",
          "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::Additive, Behavior::kThrow);
    auto fallback = rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    rig.Append("hello");

    testing::LogCapture capture;
    for (int i = 0; i < agent::kTokenCountFailureLimit; ++i) {
        CHECK(rig.Meter().CountMessages(rig.working.messages()) == 5);
    }
    CHECK(own->calls == agent::kTokenCountFailureLimit);
    CHECK(capture.Count("token counter 'own' failed: counting server down") == 1);

    // Skipped for the backoff: not even asked.
    CHECK(rig.Meter().CountMessages(rig.working.messages()) == 5);
    CHECK(own->calls == agent::kTokenCountFailureLimit);

    // Asked again once it is over.
    rig.now += agent::kTokenCountBackoff;
    own->behavior = Behavior::kCount;
    CHECK(rig.Meter().CountMessages(rig.working.messages()) == 5);
    CHECK(own->calls == agent::kTokenCountFailureLimit + 1);
    CHECK(fallback->calls == agent::kTokenCountFailureLimit + 1);
}

TEST_CASE("a counter past its budget is not used, and the next one counts",
          "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::WholeRequest, Behavior::kSlow);
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    rig.Append("hello");
    // The slow count's 1 is dropped; the additive default counts 3 + 10 + 5.
    CHECK(rig.Request() == 18);
    CHECK(own->calls == 1);
}

TEST_CASE("a counter's negative count is a failure", "[context_meter][tokens]") {
    class Negative final : public llm::TokenCounter {
    public:
        llm::CountBasis Basis() const override { return llm::CountBasis::Additive; }
        std::optional<std::int64_t> Count(const llm::TokenCountInput&) const override {
            return -1;
        }
    };
    Rig rig;
    rig.counters.Register("own", std::make_shared<Negative>());
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    rig.Append("hello");
    CHECK(rig.Meter().HistoryTokens() == 5);
}

TEST_CASE("each message is counted once, appends extend the cache, a rewrite starts it over",
          "[context_meter][tokens]") {
    Rig rig;
    auto counter = rig.Add("default", llm::CountBasis::Additive);
    rig.Append("aaaa");
    rig.Append("bb");
    CHECK(rig.Meter().HistoryTokens() == 6);
    CHECK(counter->calls == 2);
    CHECK(rig.Meter().HistoryTokens() == 6);
    CHECK(counter->calls == 2);  // cached

    rig.Append("c");
    CHECK(rig.Meter().HistoryTokens() == 7);
    CHECK(counter->calls == 3);  // only the new message

    // A rewrite in place (a fold, an elision): counted again from scratch.
    rig.working.MutateInPlace([](std::vector<llm::Message>& messages) {
        messages.erase(messages.begin());
    });
    CHECK(rig.Meter().HistoryTokens() == 3);
    CHECK(counter->calls == 5);

    // A model switch: another tokenizer, so the counts go too.
    rig.connection.model_name = "m2";
    CHECK(rig.Meter().HistoryTokens() == 3);
    CHECK(counter->calls == 7);
    CHECK(counter->last_model == "m2");
}

TEST_CASE("the fixed part is counted once per version", "[context_meter][tokens]") {
    Rig rig;
    auto counter = rig.Add("default", llm::CountBasis::Additive);
    CHECK(rig.Meter().FixedTokens(agent::FixedPart{rig.system, rig.tools, 1}) == 13);
    CHECK(rig.Meter().FixedTokens(agent::FixedPart{rig.system, rig.tools, 1}) == 13);
    CHECK(counter->calls == 1);
    rig.system = "longer system";
    CHECK(rig.Meter().FixedTokens(agent::FixedPart{rig.system, rig.tools, 2}) == 23);
    CHECK(counter->calls == 2);
}

TEST_CASE("a whole-request count is taken once per working set, fixed part and model",
          "[context_meter][tokens]") {
    Rig rig;
    auto exact = rig.Add("exact", llm::CountBasis::WholeRequest);
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "exact";
    rig.Append("hello");
    CHECK(rig.Request() == 18);
    CHECK(rig.Request() == 18);
    CHECK(exact->calls == 1);
    CHECK(exact->last_messages == 1);

    rig.Append("abc");
    CHECK(rig.Request() == 21);
    CHECK(exact->calls == 2);

    // A whole-request counter counts nothing on its own: per-message figures
    // come from the additive default.
    CHECK(rig.Meter().HistoryTokens() == 8);
    CHECK(exact->calls == 2);
}

TEST_CASE("a backed-off counter is passed over without costing the next one its counts",
          "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::Additive, Behavior::kThrow);
    auto fallback = rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    for (int i = 0; i < 4; ++i) rig.Append("abcd");
    for (int i = 0; i < agent::kTokenCountFailureLimit; ++i) {
        CHECK(rig.Meter().HistoryTokens() == 16);
    }
    const int counted = fallback->calls;
    // While "own" is backed off, the default's counts are reused, call
    // after call: nothing starts over.
    for (int i = 0; i < 5; ++i) CHECK(rig.Meter().HistoryTokens() == 16);
    CHECK(fallback->calls == counted);
    CHECK(rig.Meter().MessageTokens(3) == 4);
}

TEST_CASE("a counter that cannot count one message keeps the next counter's cache",
          "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::Additive);
    auto fallback = rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    rig.Append("abc");
    CHECK(rig.Meter().HistoryTokens() == 3);
    own->behavior = Behavior::kCannot;
    rig.Append("de");
    // "own" resumes at the message it could not count, asked once per call;
    // the default counts the whole history once and keeps it.
    CHECK(rig.Meter().HistoryTokens() == 5);
    const int after_first = fallback->calls;
    CHECK(after_first == 2);
    CHECK(rig.Meter().HistoryTokens() == 5);
    CHECK(fallback->calls == after_first);
}

TEST_CASE("a request count never adds two counters' figures", "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::Additive);
    own->fixed_only = true;  // counts the fixed part, never a message
    auto fallback = rig.Add("default", llm::CountBasis::Additive);
    fallback->scale = 2;
    rig.model_counter = "own";
    rig.Append("hello");
    // "own" counts the fixed part (13) but not the history: the request is
    // the default's alone, both halves (2 * (13 + 5)), never 13 + 10.
    CHECK(rig.Request() == 36);
}

TEST_CASE("a cannot-count answer does not reset a counter's failure streak",
          "[context_meter][tokens]") {
    Rig rig;
    auto own = rig.Add("own", llm::CountBasis::Additive, Behavior::kThrow);
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "own";
    rig.Append("abc");
    for (int i = 0; i < agent::kTokenCountFailureLimit - 1; ++i) {
        (void)rig.Meter().CountMessages(rig.working.messages());
    }
    own->behavior = Behavior::kCannot;
    (void)rig.Meter().CountMessages(rig.working.messages());
    own->behavior = Behavior::kThrow;
    (void)rig.Meter().CountMessages(rig.working.messages());  // the limit-th failure
    const int calls = own->calls;
    (void)rig.Meter().CountMessages(rig.working.messages());
    CHECK(own->calls == calls);  // backed off
}

// --- Calibration ------------------------------------------------------------

TEST_CASE("a report anchors the count: the next request is it plus what was added",
          "[context_meter][tokens][calibration]") {
    Rig rig;
    rig.Add("default", llm::CountBasis::Additive);
    rig.Append("hello");
    const agent::FixedPart fixed{rig.system, rig.tools, 1};
    CHECK_FALSE(rig.Meter().Anchored());
    const auto sent = rig.Meter().Snapshot(fixed);
    // The backend counted 100 where the counter says 18: the counter's error
    // stays out of the figure from here on.
    rig.Meter().Anchor(sent, 100);
    CHECK(rig.Meter().Anchored());
    CHECK(rig.Request() == 100);
    rig.Append("abc");
    CHECK(rig.Request() == 103);
    rig.Append("de");
    CHECK(rig.Request() == 105);

    SECTION("a change to the fixed part adds the counter's difference") {
        rig.system = "a longer system";  // 3 -> 15
        CHECK(rig.Meter().RequestTokens(agent::FixedPart{rig.system, rig.tools, 2}) == 117);
        CHECK(rig.Meter().Anchored());
    }
    SECTION("a rewrite in place ends it: counted whole again") {
        rig.working.MutateInPlace([](std::vector<llm::Message>& messages) {
            messages.erase(messages.begin());
        });
        CHECK_FALSE(rig.Meter().Anchored());
        CHECK(rig.Request() == 13 + 5);
    }
    SECTION("another model ends it: the report was another tokenizer's") {
        rig.connection.model_name = "m2";
        CHECK_FALSE(rig.Meter().Anchored());
        CHECK(rig.Request() == 13 + 10);
    }
    SECTION("a rewind ends it") {
        rig.working.Clear();
        CHECK_FALSE(rig.Meter().Anchored());
        CHECK(rig.Request() == 13);
    }
    SECTION("a later report moves it") {
        rig.Meter().Anchor(rig.Meter().Snapshot(fixed), 200);
        rig.Append("x");
        CHECK(rig.Request() == 201);
    }
}

TEST_CASE("a report of nothing does not anchor", "[context_meter][tokens][calibration]") {
    Rig rig;
    rig.Add("default", llm::CountBasis::Additive);
    rig.Append("hello");
    rig.Meter().Anchor(rig.Meter().Snapshot(agent::FixedPart{rig.system, rig.tools, 1}), 0);
    CHECK_FALSE(rig.Meter().Anchored());
    CHECK(rig.Request() == 18);
}

TEST_CASE("a whole-request counter is asked without an anchor or near the limit",
          "[context_meter][tokens][calibration]") {
    Rig rig;
    auto exact = rig.Add("exact", llm::CountBasis::WholeRequest);
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "exact";
    rig.Append("hello");
    const agent::FixedPart fixed{rig.system, rig.tools, 1};

    // No anchor: the exact count.
    CHECK(rig.Request() == 18);
    CHECK(exact->calls == 1);

    rig.Meter().Anchor(rig.Meter().Snapshot(fixed), 100);
    rig.Append("abcdefghij");  // the delta: 10
    // Far from the decision: the anchored figure, and no call.
    CHECK(rig.Meter().RequestTokens(fixed) == 110);
    CHECK(rig.Meter().RequestTokens(fixed, 1000) == 110);
    CHECK(exact->calls == 1);
    // Within twice the delta of it (110 + 10 >= 120): asked, and kept for
    // the working set it counted.
    CHECK(rig.Meter().RequestTokens(fixed, 120) == 28);
    CHECK(exact->calls == 2);
    CHECK(rig.Meter().RequestTokens(fixed) == 28);
    CHECK(exact->calls == 2);
}

TEST_CASE("with only a whole-request counter, an anchor cannot be carried forward",
          "[context_meter][tokens][calibration]") {
    Rig rig;
    auto exact = rig.Add("exact", llm::CountBasis::WholeRequest);
    rig.config.token_counter = "exact";
    rig.Append("hello");
    const agent::FixedPart fixed{rig.system, rig.tools, 1};
    rig.Meter().Anchor(rig.Meter().Snapshot(fixed), 100);
    rig.Append("abc");
    // Nothing counts the delta alone: the whole request is counted.
    CHECK(rig.Request() == 21);
    CHECK(exact->calls == 1);
}

TEST_CASE("Measure says whether a figure is the anchored one", "[context_meter][tokens][calibration]") {
    Rig rig;
    auto exact = rig.Add("exact", llm::CountBasis::WholeRequest);
    rig.Add("default", llm::CountBasis::Additive);
    rig.model_counter = "exact";
    rig.Append("hello");
    const agent::FixedPart fixed{rig.system, rig.tools, 1};

    auto measured = rig.Meter().Measure(fixed);
    REQUIRE(measured.known);
    CHECK_FALSE(measured.calibrated);
    CHECK(measured.tokens == 18);  // the exact count, cached

    // A report of that very request supersedes the cached count of it.
    rig.Meter().Anchor(rig.Meter().Snapshot(fixed), 100);
    measured = rig.Meter().Measure(fixed);
    REQUIRE(measured.known);
    CHECK(measured.calibrated);
    CHECK(measured.tokens == 100);

    // Counted whole, the anchor left out (a compaction's before and after).
    CHECK(rig.Meter().CountWhole(fixed) == 18);
    CHECK(exact->calls == 2);
}

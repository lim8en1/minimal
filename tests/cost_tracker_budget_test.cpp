// cost-tracker's spend ceiling (budget_gate.hpp): what a run has spent --
// stored turns and running rounds, its subagents included -- against the
// run's budget, and the refusals when it cannot be checked.

#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "minimal/plugins/plugin_storage.hpp"
#include "temp_dir.hpp"

// Relative, as cost_tracker_test.cpp reaches this plugin's headers.
#include "../plugins/server/cost-tracker/budget_gate.hpp"
#include "../plugins/server/cost-tracker/cost_settings.hpp"

using namespace minimal;
using namespace minimal::cost_tracker;

namespace {

// $1 per million input tokens, $10 per million output.
RateSources Prices() {
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 1.0, "output": 10.0}})");
    return sources;
}

struct Harness {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugin_storage.db"};
    CostStore store{&storage};
    InFlightUsage in_flight;
    SessionIndex index{store};
    RateTable rates{Prices(), &storage};
    BudgetGate gate{store, rates, in_flight, index, /*max_session_usd=*/0.0};

    std::vector<agent::RoundUsage> rounds;
    nlohmann::json options;

    // A stored turn costing `usd` at m1's output price.
    void Spent(const std::string& session, const std::string& parent, double usd) {
        TurnRecord turn;
        turn.model = "m1";
        turn.usage.output_tokens = static_cast<std::int64_t>(usd * 100000);
        store.AppendTurn(session, parent, "", turn);
    }

    std::optional<std::string> Ask(const std::string& session, const std::string& parent,
                                   const std::string& root, std::int64_t next_input = 0,
                                   const std::string& model = "m1") {
        const agent::RoundGateRequest request{session, parent, root, model, 1, rounds,
                                              next_input, std::nullopt, options};
        return gate.Check(request);
    }
};

agent::RoundUsage Round(std::int64_t output_tokens, bool estimated = false) {
    agent::RoundUsage round;
    round.model = "m1";
    round.usage.output_tokens = static_cast<int>(output_tokens);
    round.usage_estimated = estimated;
    return round;
}

}  // namespace

TEST_CASE("budget: no budget, no refusal", "[cost_tracker][budget]") {
    Harness h;
    h.Spent("root", "", 100.0);
    CHECK_FALSE(h.Ask("root", "", "root"));
}

TEST_CASE("budget: the run's spend counts its subagents", "[cost_tracker][budget]") {
    Harness h;
    h.gate.SetMaxSessionUsd(5.0);
    h.Spent("root", "", 2.0);
    h.Spent("child", "root", 2.0);
    CHECK_FALSE(h.Ask("root", "", "root"));
    h.Spent("grandchild", "child", 1.5);
    // Asked from the grandchild, whose edge only the request carries yet.
    const auto refusal = h.Ask("grandchild", "child", "root");
    REQUIRE(refusal);
    CHECK(refusal->find("budget reached: $5.5000 of $5.0000") == 0);
    CHECK(h.Ask("root", "", "root"));
}

TEST_CASE("budget: the run's own option outranks the configured ceiling",
          "[cost_tracker][budget]") {
    Harness h;
    h.gate.SetMaxSessionUsd(1.0);
    h.Spent("root", "", 2.0);
    CHECK(h.Ask("root", "", "root"));
    h.options = {{"max_usd", 10}};
    CHECK_FALSE(h.Ask("root", "", "root"));
    h.options = {{"max_usd", 0}};   // none for this run
    CHECK_FALSE(h.Ask("root", "", "root"));
}

TEST_CASE("budget: the running turn's rounds come from the request", "[cost_tracker][budget]") {
    Harness h;
    h.options = {{"max_usd", 1}};
    // Nothing stored, nothing in flight yet: only the request knows.
    h.rounds = {Round(60000), Round(50000)};   // $0.60 + $0.50
    CHECK(h.Ask("root", "", "root"));
    h.rounds = {Round(60000)};
    CHECK_FALSE(h.Ask("root", "", "root"));
}

TEST_CASE("budget: the next request's estimated input counts", "[cost_tracker][budget]") {
    Harness h;
    h.options = {{"max_usd", 1}};
    h.Spent("root", "", 0.5);
    CHECK_FALSE(h.Ask("root", "", "root", /*next_input=*/100000));   // +$0.10
    const auto refusal = h.Ask("root", "", "root", /*next_input=*/600000);   // +$0.60
    REQUIRE(refusal);
    CHECK(refusal->find("would add about $0.6000") != std::string::npos);
}

TEST_CASE("budget: what cannot be priced refuses rather than spends", "[cost_tracker][budget]") {
    Harness h;
    h.options = {{"max_usd", 100}};
    auto refusal = h.Ask("root", "", "root", 10, /*model=*/"mystery");
    REQUIRE(refusal);
    CHECK(refusal->find("model 'mystery' has no price") != std::string::npos);
    h.rounds = {Round(1000, /*estimated=*/true)};
    refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->find("cannot be checked") != std::string::npos);
}

TEST_CASE("budget: run options are checked; a bad one throws (the gate fails closed)",
          "[cost_tracker][budget]") {
    CHECK_FALSE(ParseRunBudget(nullptr));
    CHECK(ParseRunBudget({{"max_usd", 2.5}}) == std::optional<double>(2.5));
    CHECK_THROWS(ParseRunBudget({{"max_usd", -1}}));
    CHECK_THROWS(ParseRunBudget({{"max_usd", "five"}}));
    CHECK_THROWS(ParseRunBudget({{"max_spend", 5}}));
}

TEST_CASE("budget: max_session_usd is read from the plugin config", "[cost_tracker][budget]") {
    CHECK(ParseCostSettings(nlohmann::json::object(), nullptr).max_session_usd == 0.0);
    CHECK(ParseCostSettings({{"max_session_usd", 3.5}}, nullptr).max_session_usd == 3.5);
    CHECK_THROWS(ParseCostSettings({{"max_session_usd", -1}}, nullptr));
}

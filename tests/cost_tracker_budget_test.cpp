// cost-tracker's spend ceiling (budget_gate.hpp): what a run has spent --
// stored turns and running rounds, its subagents included -- against the
// run's budget, and the refusals when it cannot be checked.

#include <algorithm>
#include <atomic>
#include <map>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/testing/temp_dir.hpp"

// Relative, as cost_tracker_test.cpp reaches this plugin's headers.
#include "../plugins/server/cost-tracker/budget_gate.hpp"
#include "../plugins/server/cost-tracker/cost_observer.hpp"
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
    // Run groups as a test names them: group id -> members, member -> group.
    std::map<std::string, std::vector<std::string>> group_members;
    bool members_unlistable = false;
    bool group_unreadable = false;  // group_of throws, as core's directory does then
    BudgetGate gate{store, rates, in_flight, index, /*max_session_usd=*/0.0, Groups()};

    std::vector<agent::RoundUsage> rounds;
    std::uint64_t turn = 1;
    nlohmann::json options;
    // Where the next request goes: no provider, unless a test names one.
    agent::RequestProvider provider;

    GroupDirectory Groups() {
        GroupDirectory groups;
        groups.group_of = [this](const std::string& session) -> std::optional<agent::SessionGroupInfo> {
            if (group_unreadable) throw std::runtime_error("the session's run group could not be read");
            for (const auto& [id, members] : group_members) {
                if (std::find(members.begin(), members.end(), session) != members.end()) {
                    agent::SessionGroupInfo info;
                    info.group_id = id;
                    info.name = id;
                    return info;
                }
            }
            return std::nullopt;
        };
        groups.members = [this](const std::string& id) -> std::optional<std::vector<std::string>> {
            if (members_unlistable) return std::nullopt;
            const auto it = group_members.find(id);
            if (it == group_members.end()) return std::nullopt;
            return it->second;
        };
        return groups;
    }

    // A stored turn costing `usd` at m1's output price.
    void Spent(const std::string& session, const std::string& parent, double usd) {
        TurnRecord turn;
        turn.model = "m1";
        turn.usage.output_tokens = static_cast<std::int64_t>(usd * 100000);
        store.AppendTurn(session, parent, "", turn);
    }

    std::optional<agent::RoundRefusal> Ask(const std::string& session, const std::string& parent,
                                   const std::string& root, std::int64_t next_input = 0,
                                   const std::string& model = "m1") {
        // A session with a launcher is that launcher's child session here.
        const agent::RoundGateRequest request{session, parent, root, parent.empty() ? 0 : 1,
                                              model,   provider, 1,      turn, rounds,
                                              next_input, std::nullopt, options};
        return gate.Check(request);
    }
};

agent::RoundUsage Round(std::int64_t output_tokens, bool estimated = false,
                        std::uint64_t turn = 1) {
    agent::RoundUsage round;
    round.model = "m1";
    round.usage.output_tokens = static_cast<int>(output_tokens);
    round.usage_estimated = estimated;
    round.turn = turn;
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
    CHECK(refusal->reason.find("budget reached: $5.5000 of $5.0000") == 0);
    CHECK(refusal->code == kRunBudgetCode);
    CHECK(h.Ask("root", "", "root"));
}

TEST_CASE("budget: a check re-reads no history the store has not written since the last",
          "[cost_tracker][budget][regression]") {
    // Every provider request is checked, and the rounds of a running turn
    // write nothing: the gate used to reload and decode the whole run's
    // histories each time, under the commit lock. A blob replaced behind the
    // store's back (no write through it, so no generation move) shows which
    // checks read it.
    Harness h;
    h.gate.SetMaxSessionUsd(5.0);
    h.Spent("root", "", 2.0);
    h.Spent("child", "root", 1.0);
    CHECK_FALSE(h.Ask("root", "", "root"));
    h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "child", "not json");
    CHECK_FALSE(h.Ask("root", "", "root"));   // answered from what the last check read
    // Another session's write leaves this one's memory standing...
    h.Spent("root", "", 1.0);
    CHECK_FALSE(h.Ask("root", "", "root"));
    // ...a write to it moves its stamp: the next check reads it again -- and
    // now meets the corrupt blob, and fails closed.
    h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "child",
                  R"({"parent_session_id": "root", "turns": []})");
    h.Spent("child", "root", 0.5);
    h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "child", "not json");
    const auto refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("unreadable") != std::string::npos);
    CHECK(refusal->code == kRunBudgetUncheckedCode);
}

TEST_CASE("budget: a write between checks is counted by the next one",
          "[cost_tracker][budget]") {
    Harness h;
    h.gate.SetMaxSessionUsd(5.0);
    h.Spent("root", "", 4.0);
    CHECK_FALSE(h.Ask("root", "", "root"));
    h.Spent("root", "", 2.0);
    const auto refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("budget reached: $6.0000 of $5.0000") == 0);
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
    CHECK(refusal->reason.find("would add about $0.6000") != std::string::npos);
}

TEST_CASE("budget: what cannot be priced refuses rather than spends", "[cost_tracker][budget]") {
    Harness h;
    h.options = {{"max_usd", 100}};
    auto refusal = h.Ask("root", "", "root", 10, /*model=*/"mystery");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("model 'mystery' has no price") != std::string::npos);
    CHECK(refusal->code == kRunBudgetUncheckedCode);
    h.rounds = {Round(1000, /*estimated=*/true)};
    refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("cannot be checked") != std::string::npos);
}

TEST_CASE("budget: a failed turn's partial cost counts at its floor", "[cost_tracker][budget]") {
    Harness h;
    h.options = {{"max_usd", 1}};
    TurnRecord failed;
    failed.model = "m1";
    failed.usage.output_tokens = 50000;   // $0.50 reported before the failure
    failed.usage.usage_partial = true;
    h.store.AppendTurn("root", "", "", failed);
    // A floor is a price, not an unknown: the run goes on under its budget...
    CHECK_FALSE(h.Ask("root", "", "root"));
    // ...and the floor counts toward reaching it.
    h.Spent("root", "", 0.6);
    const auto refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("budget reached: $1.1000 of $1.0000") == 0);
}

TEST_CASE("budget: a server keeping no cost history refuses a budget", "[cost_tracker][budget]") {
    CostStore no_store{nullptr};
    InFlightUsage in_flight;
    SessionIndex index{no_store};
    RateTable rates{Prices(), nullptr};
    BudgetGate gate{no_store, rates, in_flight, index, 5.0};
    const std::vector<agent::RoundUsage> rounds;
    const nlohmann::json options;
    const auto refusal = gate.Check({"s", "", "s", 0, "m1", {}, 1, 1, rounds, 0, std::nullopt, options});
    REQUIRE(refusal);
    CHECK(refusal->reason.find("keeps no cost history") != std::string::npos);
    CHECK(refusal->code == kRunBudgetUncheckedCode);
}

TEST_CASE("budget: a session tree it cannot read refuses with the unchecked code",
          "[cost_tracker][budget]") {
    // The index lists the store on first use; a storage error there is a
    // budget that cannot be checked, said with its code -- not a gate that
    // threw.
    Harness h;
    h.Spent("root", "", 0.1);
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open((h.dir.path() / "plugin_storage.db").c_str(), &raw) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "ALTER TABLE plugin_kv RENAME TO plugin_kv_hidden;", nullptr,
                         nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    SECTION("the run's") {
        h.options = {{"max_usd", 1}};
        const auto refusal = h.Ask("root", "", "root");
        REQUIRE(refusal);
        CHECK(refusal->reason.find("session tree is unreadable") != std::string::npos);
        CHECK(refusal->code == kRunBudgetUncheckedCode);
    }
    SECTION("the group's") {
        h.group_members["g"] = {"root"};
        h.options = {{"group_max_usd", 1}};
        const auto refusal = h.Ask("root", "", "root");
        REQUIRE(refusal);
        CHECK(refusal->reason.find("session tree is unreadable") != std::string::npos);
        CHECK(refusal->code == kGroupBudgetUncheckedCode);
    }
}

TEST_CASE("budget: a turn being committed counts once", "[cost_tracker][budget]") {
    // The observer's commit (store append, then in-flight clear) holds the
    // commit lock; between the two steps the turn is on both sides.
    Harness h;
    h.options = {{"max_usd", 1}};
    h.in_flight.RecordRound("root", Round(60000));   // $0.60, in flight
    std::atomic<bool> mid_commit{false};
    std::thread observer([&] {
        const auto commit = h.in_flight.LockCommits();
        h.Spent("root", "", 0.6);                     // ... and now stored too
        mid_commit = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        h.in_flight.Clear("root");
    });
    while (!mid_commit) std::this_thread::yield();
    // Asked mid-commit: waits for it, then counts $0.60, not $1.20.
    CHECK_FALSE(h.Ask("root", "", "root"));
    observer.join();
}

TEST_CASE("budget: run options are checked; a bad one throws (the gate fails closed)",
          "[cost_tracker][budget]") {
    CHECK_FALSE(ParseRunBudget(nullptr).max_usd);
    CHECK_FALSE(ParseRunBudget(nullptr).group_max_usd);
    CHECK(ParseRunBudget({{"max_usd", 2.5}}).max_usd == std::optional<double>(2.5));
    const auto both = ParseRunBudget({{"max_usd", 1}, {"group_max_usd", 20}});
    CHECK(both.max_usd == std::optional<double>(1.0));
    CHECK(both.group_max_usd == std::optional<double>(20.0));
    CHECK_THROWS(ParseRunBudget({{"max_usd", -1}}));
    CHECK_THROWS(ParseRunBudget({{"max_usd", "five"}}));
    CHECK_THROWS(ParseRunBudget({{"group_max_usd", -1}}));
    CHECK_THROWS(ParseRunBudget({{"max_spend", 5}}));
}

TEST_CASE("budget: max_session_usd is read from the plugin config", "[cost_tracker][budget]") {
    CHECK(ParseCostSettings(nlohmann::json::object(), nullptr).max_session_usd == 0.0);
    CHECK(ParseCostSettings({{"max_session_usd", 3.5}}, nullptr).max_session_usd == 3.5);
    CHECK_THROWS(ParseCostSettings({{"max_session_usd", -1}}, nullptr));
}

TEST_CASE("budget: an earlier turn still in flight counts beside the running one",
          "[cost_tracker][budget][regression]") {
    // M4: the observer queue lags -- turn 1's completion is still queued, so
    // its rounds sit in the in-flight table while turn 2 runs. The request's
    // rounds stand in for turn 2's only, never for turn 1's.
    Harness h;
    h.options = {{"max_usd", 1}};
    h.in_flight.RecordRound("root", Round(60000, false, /*turn=*/1));   // $0.60, turn 1
    h.turn = 2;
    h.rounds = {Round(50000, false, 2)};                                // $0.50, turn 2
    const auto refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("budget reached: $1.1000 of $1.0000") == 0);
}

TEST_CASE("budget: the running turn's rounds the observer already saw count once",
          "[cost_tracker][budget]") {
    Harness h;
    h.options = {{"max_usd", 1}};
    // The observer caught up: the table holds turn 2's round, and the request
    // carries the same round.
    h.in_flight.RecordRound("root", Round(60000, false, 2));
    h.turn = 2;
    h.rounds = {Round(60000, false, 2)};
    CHECK_FALSE(h.Ask("root", "", "root"));   // $0.60, not $1.20
}

TEST_CASE("in-flight rounds are kept per turn: a turn's completion clears its own",
          "[cost_tracker][budget][regression]") {
    Harness h;
    CostSessionObserver observer(h.store, h.in_flight);
    agent::SessionInfo info;
    info.session_id = "root";
    observer.OnProviderRound(info, Round(10000, false, 1));
    observer.OnProviderRound(info, Round(20000, false, 2));   // turn 2 began first
    agent::TurnSummary summary;
    summary.model = "m1";
    summary.turn = 1;
    summary.turn_usage.output_tokens = 10000;
    observer.OnTurnCompleted(info, summary);
    const auto live = h.in_flight.Records("root");
    REQUIRE(live.size() == 1);
    CHECK(live[0].usage.output_tokens == 20000);   // turn 2's round survived
    CHECK(h.in_flight.Records("root", /*except_turn=*/2).empty());
}

TEST_CASE("in-flight rounds: a completion leaves an earlier turn whose end was dropped",
          "[cost_tracker][budget][regression]") {
    // The observer queue is bounded: turn 1's completion was dropped, so no
    // stored record holds its spend and its rounds are the only count of it.
    // Turn 2's completion must not take them along.
    InFlightUsage in_flight;
    in_flight.RecordRound("root", Round(10000, false, 1));
    in_flight.RecordRound("root", Round(20000, false, 2));
    in_flight.RecordRound("root", Round(30000, false, 3));
    in_flight.ClearTurn("root", 2);
    const auto live = in_flight.Records("root");
    REQUIRE(live.size() == 2);
    CHECK(live[0].usage.output_tokens + live[1].usage.output_tokens == 40000);
    in_flight.Clear("root");   // the session's end is what drops them
    CHECK(in_flight.Records("root").empty());
}

TEST_CASE("in-flight rounds: a turn that never ran clears nothing",
          "[cost_tracker][budget]") {
    InFlightUsage in_flight;
    in_flight.RecordRound("root", Round(10000, false, 0));   // a round with no turn number
    in_flight.RecordRound("root", Round(20000, false, 1));
    in_flight.ClearTurn("root", 0);   // TurnSummary::turn of a turn a gate rejected
    CHECK(in_flight.Records("root").size() == 2);
    in_flight.ClearTurn("root", 1);
    CHECK(in_flight.Records("root").size() == 1);
}

TEST_CASE("group budget: the group's whole spend stops a member's run",
          "[cost_tracker][budget][groups]") {
    Harness h;
    h.group_members["g"] = {"a", "b", "c"};
    h.options = {{"group_max_usd", 1}};
    h.Spent("a", "", 0.3);
    h.Spent("b", "", 0.3);
    h.Spent("b-sub", "b", 0.2);   // a member's subagent counts too
    CHECK_FALSE(h.Ask("c", "", "c"));   // $0.80 of $1
    // c's running turn tips it over.
    h.rounds = {Round(25000)};          // +$0.25
    const auto refusal = h.Ask("c", "", "c");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("group budget reached: $1.0500 of $1.0000 spent by group 'g' (3 run(s)") ==
          0);
    CHECK(refusal->code == kGroupBudgetCode);
    // A subagent of a member asks in its root's group (the subagent itself is
    // in none: asked by its own id, the group could not be checked).
    h.rounds.clear();
    h.Spent("c", "", 0.25);
    const auto sub = h.Ask("c-sub", "c", "c");
    REQUIRE(sub);
    CHECK(sub->reason.find("group budget reached: $1.0500 of $1.0000 spent by group 'g' (3 run(s)") ==
          0);
    CHECK(sub->code == kGroupBudgetCode);
}

TEST_CASE("group budget: max_usd stays the run's own", "[cost_tracker][budget][groups]") {
    Harness h;
    h.group_members["g"] = {"a", "b"};
    h.Spent("a", "", 0.9);
    h.options = {{"max_usd", 0.5}, {"group_max_usd", 5}};
    CHECK_FALSE(h.Ask("b", "", "b"));   // b spent nothing; the group is under $5
    h.Spent("b", "", 0.6);
    const auto refusal = h.Ask("b", "", "b");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("budget reached: $0.6000 of $0.5000 spent by this run") == 0);
    CHECK(refusal->code == kRunBudgetCode);
}

TEST_CASE("group budget: a run over its own budget is refused for that, whatever its group",
          "[cost_tracker][budget][groups]") {
    Harness h;
    h.Spent("loner", "", 0.6);
    h.options = {{"max_usd", 0.5}, {"group_max_usd", 5}};
    // In no group: the group budget cannot be checked, but the run's own,
    // which it is over, is what the refusal is for.
    const auto refusal = h.Ask("loner", "", "loner");
    REQUIRE(refusal);
    CHECK(refusal->reason.find("budget reached: $0.6000 of $0.5000 spent by this run") == 0);
    CHECK(refusal->code == kRunBudgetCode);
    // Under its own budget, the group's that cannot be checked refuses.
    h.options = {{"max_usd", 5}, {"group_max_usd", 5}};
    const auto unchecked = h.Ask("loner", "", "loner");
    REQUIRE(unchecked);
    CHECK(unchecked->code == kGroupBudgetUncheckedCode);
}

TEST_CASE("group budget: what it cannot check refuses", "[cost_tracker][budget][groups]") {
    Harness h;
    h.options = {{"group_max_usd", 5}};
    SECTION("a run in no group") {
        const auto refusal = h.Ask("loner", "", "loner");
        REQUIRE(refusal);
        CHECK(refusal->reason.find("the group's $5.0000 budget cannot be checked: this run is in no run "
                            "group") == 0);
        CHECK(refusal->code == kGroupBudgetUncheckedCode);
    }
    SECTION("a group that could not be read: not \"in no group\", and the run's budget first") {
        h.group_members["g"] = {"a"};
        h.group_unreadable = true;
        auto refusal = h.Ask("a", "", "a");
        REQUIRE(refusal);
        CHECK(refusal->reason.find("could not be read") != std::string::npos);
        CHECK(refusal->code == kGroupBudgetUncheckedCode);
        h.Spent("a", "", 0.6);
        h.options = {{"max_usd", 0.5}, {"group_max_usd", 5}};
        refusal = h.Ask("a", "", "a");
        REQUIRE(refusal);
        CHECK(refusal->code == kRunBudgetCode);
    }
    SECTION("members that cannot be listed") {
        h.group_members["g"] = {"a"};
        h.members_unlistable = true;
        const auto refusal = h.Ask("a", "", "a");
        REQUIRE(refusal);
        CHECK(refusal->reason.find("cannot be listed") != std::string::npos);
        CHECK(refusal->code == kGroupBudgetUncheckedCode);
    }
    SECTION("a member's unreadable history") {
        h.group_members["g"] = {"a", "b"};
        h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "b", "not json");
        const auto refusal = h.Ask("a", "", "a");
        REQUIRE(refusal);
        CHECK(refusal->reason.find("unreadable") != std::string::npos);
        CHECK(refusal->code == kGroupBudgetUncheckedCode);
    }
    SECTION("a server that cannot tell groups apart") {
        BudgetGate blind{h.store, h.rates, h.in_flight, h.index, 0.0};
        const std::vector<agent::RoundUsage> rounds;
        const auto refusal =
            blind.Check({"a", "", "a", 0, "m1", {}, 1, 1, rounds, 0, std::nullopt, h.options});
        REQUIRE(refusal);
        CHECK(refusal->reason.find("cannot tell which run group") != std::string::npos);
        CHECK(refusal->code == kGroupBudgetUncheckedCode);
    }
}

TEST_CASE("budget: a running turn mixing reported and unreported rounds counts at its floor",
          "[cost_tracker][budget][regression]") {
    // Each request round was its own record: the estimated one unpriced, so
    // the check refused as unchecked mid-turn -- though the turn, once
    // recorded, prices its reported rounds as a floor.
    Harness h;
    h.options = {{"max_usd", 1}};
    h.rounds = {Round(50000), Round(1000, /*estimated=*/true)};   // $0.50, then an unknown
    CHECK_FALSE(h.Ask("root", "", "root"));
    h.rounds = {Round(110000), Round(1000, /*estimated=*/true)};  // $1.10 of floor
    const auto refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->code == kRunBudgetCode);
}

TEST_CASE("budget: a malformed run option refuses with its stop code",
          "[cost_tracker][budget][regression]") {
    // The parse error escaped Check(): the refusal lost its stable code.
    Harness h;
    h.options = {{"max_usd", -1}};
    auto refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->code == kRunBudgetUncheckedCode);
    CHECK(refusal->reason.find("cannot be checked") != std::string::npos);
    h.options = {{"group_max_usd", "twenty"}};
    refusal = h.Ask("root", "", "root");
    REQUIRE(refusal);
    CHECK(refusal->code == kGroupBudgetUncheckedCode);
}

TEST_CASE("budget: a model slice that reported nothing beside one that did is no unpriced turn",
          "[cost_tracker][budget][regression]") {
    // The running turn folded per model: a mid-turn model switch whose
    // rounds went unreported made a slice of its own, unpriced, and the
    // check refused mid-turn on rounds that reported nothing. (The turn's
    // record, one row under its last model, is another matter: see
    // InFlightUsage::Records.)
    Harness h;
    h.options = {{"max_usd", 1}};
    agent::RoundUsage other = Round(1000, /*estimated=*/true);
    other.model = "m2";   // no price, and nothing reported for it
    h.rounds = {Round(50000), other};   // $0.50 reported on m1
    CHECK_FALSE(h.Ask("root", "", "root"));

    InFlightUsage table;
    for (const auto& round : h.rounds) table.RecordRound("s", round);
    const auto records = table.Records("s");
    REQUIRE(records.size() == 1);
    CHECK(records[0].model == "m1");
    CHECK(records[0].usage.usage_reported);
    CHECK(records[0].usage.usage_partial);
}

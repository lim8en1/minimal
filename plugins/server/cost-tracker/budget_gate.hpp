#pragma once

// The spend ceilings: a round gate (agent/round_gate.hpp) that refuses the
// next provider request once a run -- or the run group it belongs to -- has
// spent its budget. A run is a top-level session and every subagent under it:
// fanning work out to subagents must not be a way around the ceiling.
//
// THE BUDGETS, from the run options (`minimal run --plugin-option
// cost-tracker.KEY=N`, or a group's `minimal group create --plugin-option`,
// which every member's run inherits):
//   - max_usd: this run's, else plugins.d's `max_session_usd` (live); 0 means
//     none;
//   - group_max_usd: the whole group's -- every member's run, their subagents
//     included. No default; 0 means none. A run that names one and is in no
//     group is refused: a limit it cannot apply is not waved through.
//
// THE SPEND, per request: every stored turn of the sessions counted, plus
// their running turns' rounds. The asking session's running turn comes from
// the request itself (the observer that fills the in-flight table runs on its
// own thread and may not have seen the last round yet); its other turns still
// in the table -- one whose completion the observer has not processed yet --
// count beside it, told apart by the turn's identity (RoundUsage::turn). A
// turn the observer is committing (in-flight table -> store) is read under its
// commit lock, so it counts once. Rounds the observer has not processed yet
// (its queue runs behind) are the one window left unseen.
// Refused once the spend -- or the spend plus the next request's estimated
// input -- reaches the budget. A response's output is only known once it is
// paid for, so a run can overshoot by at most one response's output.
//
// PARALLEL MEMBERS OVERSHOOT A GROUP BUDGET by what they have in flight: each
// member's gate checks before its own request and the bill lands after the
// response, so members asking at once each see the others' spend without the
// requests they are about to send. The overshoot is bounded by one response
// per member running at the time.
//
// STOP CODES (RoundRefusal::code; stable, a contract scripts match on):
// run_budget / group_budget when the spend reached the budget,
// run_budget_unchecked / group_budget_unchecked when it could not be checked.
//
// FAILS CLOSED: a budget it cannot check (a model with no price, a turn none
// of whose rounds the backend reported, an unreadable history, a malformed
// run option, no cost history kept at all, a group it cannot list) refuses
// rather than lets spending through, and says how to proceed. A turn with
// some rounds reported counts at that floor, running or recorded.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "cost_model.hpp"
#include "cost_store.hpp"
#include "group_spend.hpp"
#include "in_flight.hpp"
#include "minimal/agent/round_gate.hpp"
#include "session_index.hpp"

namespace minimal::cost_tracker {

inline constexpr char kRunBudgetCode[] = "run_budget";
inline constexpr char kRunBudgetUncheckedCode[] = "run_budget_unchecked";
inline constexpr char kGroupBudgetCode[] = "group_budget";
inline constexpr char kGroupBudgetUncheckedCode[] = "group_budget_unchecked";

class BudgetGate final : public agent::RoundGate {
public:
    // All borrowed; process lifetime (the plugin's shared state). `groups`
    // answers group_max_usd; one not available() refuses it.
    BudgetGate(const CostStore& store, const RateTable& rates, const InFlightUsage& in_flight,
               SessionIndex& index, double max_session_usd, GroupDirectory groups = {})
        : store_(store), rates_(rates), in_flight_(in_flight), index_(index),
          max_session_usd_(max_session_usd), groups_(std::move(groups)) {}

    // plugins.d's max_session_usd, swapped by minimal_plugin_reconfigure.
    void SetMaxSessionUsd(double usd) { max_session_usd_.store(usd); }

    std::optional<agent::RoundRefusal> Check(const agent::RoundGateRequest& request) override;

private:
    // What a set of sessions spent: the priced cost, and how many turns have
    // no price. Sums: each session's share adds up.
    struct Spend {
        double cost = 0.0;
        int unpriced_turns = 0;
    };

    // The sessions' stored turns, plus their rounds in flight -- the asking
    // session's running turn from the request. nullopt with `problem` set
    // when a history cannot be read. Exact only with the commit lock held
    // (a turn is seen on one side of the commit, never both); a call
    // without it only warms the StoredSpend memory.
    std::optional<Spend> Spent(const std::vector<std::string>& sessions,
                               const agent::RoundGateRequest& request,
                               std::string& problem) const;
    // One session's stored spend, remembered while its history and the
    // rates stay as they were (CostStore::session_generation, the rates'
    // generation): a check runs before EVERY provider request, and the
    // rounds of a running turn write nothing, so most checks re-read
    // nothing -- nor does another session's commit make them. nullopt with
    // `problem` set when the history cannot be read.
    std::optional<Spend> StoredSpend(const std::string& session_id, std::string& problem) const;

    const CostStore& store_;
    const RateTable& rates_;
    const InFlightUsage& in_flight_;
    SessionIndex& index_;
    std::atomic<double> max_session_usd_;
    GroupDirectory groups_;

    // StoredSpend's memory: each session's spend with the stamps it was
    // read at. At most kMaxRememberedFolds sessions; past it, one goes for
    // each one added.
    struct SpendMemo {
        std::uint64_t session_generation = 0;
        std::uint64_t rates_generation = 0;
        Spend spend;
    };
    mutable std::mutex spent_mtx_;
    mutable std::unordered_map<std::string, SpendMemo> spent_;
};

// The run options this plugin takes; each nullopt when not named.
struct RunBudget {
    std::optional<double> max_usd;
    std::optional<double> group_max_usd;
};

// {"max_usd": <number >= 0>, "group_max_usd": <number >= 0>}, either
// optional. Throws config::ConfigError on anything else -- the gate then
// fails closed with the reason.
RunBudget ParseRunBudget(const nlohmann::json& options);

}  // namespace minimal::cost_tracker

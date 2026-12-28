#pragma once

// The spend ceiling: a round gate (agent/round_gate.hpp) that refuses the next
// provider request once a run has spent its budget. A run is a top-level
// session and every subagent under it -- fanning work out to subagents must
// not be a way around the ceiling.
//
// THE BUDGET. The run option `max_usd` (`minimal -p --plugin-option
// cost-tracker.max_usd=5`) when the run names one, else plugins.d's
// `max_session_usd` (live); 0 means none.
//
// THE SPEND, per request: every stored turn of the run's sessions, plus their
// running turns' rounds. The asking session's running turn comes from the
// request itself (the observer that fills the in-flight table runs on its own
// thread and may not have seen the last round yet); its other turns still in
// the table -- one whose completion the observer has not processed yet --
// count beside it, told apart by the turn's identity (RoundUsage::turn). A
// turn the observer is committing (in-flight table -> store) is read under its
// commit lock, so it counts once. Rounds the observer has not processed yet
// (its queue runs behind) are the one window left unseen.
// Refused once the spend -- or the spend plus the next request's estimated
// input -- reaches the budget. A response's output is only known once it is
// paid for, so a run can overshoot by at most one response's output.
//
// FAILS CLOSED: a budget it cannot check (a model with no price, a round whose
// usage the backend did not report, an unreadable history, no cost history
// kept at all) refuses rather than lets spending through, and says how to
// proceed.

#include <atomic>
#include <memory>
#include <optional>
#include <string>

#include "cost_model.hpp"
#include "cost_store.hpp"
#include "in_flight.hpp"
#include "minimal/agent/round_gate.hpp"
#include "session_index.hpp"

namespace minimal::cost_tracker {

class BudgetGate final : public agent::RoundGate {
public:
    // All borrowed; process lifetime (the plugin's shared state).
    BudgetGate(const CostStore& store, const RateTable& rates, const InFlightUsage& in_flight,
               SessionIndex& index, double max_session_usd)
        : store_(store), rates_(rates), in_flight_(in_flight), index_(index),
          max_session_usd_(max_session_usd) {}

    // plugins.d's max_session_usd, swapped by minimal_plugin_reconfigure.
    void SetMaxSessionUsd(double usd) { max_session_usd_.store(usd); }

    std::optional<std::string> Check(const agent::RoundGateRequest& request) override;

private:
    const CostStore& store_;
    const RateTable& rates_;
    const InFlightUsage& in_flight_;
    SessionIndex& index_;
    std::atomic<double> max_session_usd_;
};

// The run options this plugin takes: {"max_usd": <number >= 0>}; nullopt when
// it names no budget. Throws config::ConfigError on anything else -- the gate
// then fails closed with the reason.
std::optional<double> ParseRunBudget(const nlohmann::json& options);

}  // namespace minimal::cost_tracker

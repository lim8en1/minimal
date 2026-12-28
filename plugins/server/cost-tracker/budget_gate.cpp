#include "budget_gate.hpp"

#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>

#include "cost_command.hpp"
#include "minimal/common/config_reader.hpp"

namespace minimal::cost_tracker {

namespace {

// One round of the asking session's running turn, as the record Aggregate
// prices. An estimated round's tokens are fabricated, and an all-zero one
// reported nothing: either counts as unreported, the rule the in-flight table
// and the turn record follow.
TurnRecord RecordOf(const agent::RoundUsage& round) {
    TurnRecord record;
    record.model = round.model;
    record.usage.input_tokens = round.usage.input_tokens;
    record.usage.output_tokens = round.usage.output_tokens;
    record.usage.cache_read_tokens = round.usage.cache_read_input_tokens;
    record.usage.cache_write_tokens = round.usage.cache_creation_input_tokens;
    record.usage.usage_reported =
        !round.usage_estimated &&
        (round.usage.input_tokens > 0 || round.usage.output_tokens > 0 ||
         round.usage.cache_read_input_tokens > 0 || round.usage.cache_creation_input_tokens > 0);
    return record;
}

}  // namespace

std::optional<double> ParseRunBudget(const nlohmann::json& options) {
    if (options.is_null()) return std::nullopt;
    config::Reader reader(options, "--plugin-option cost-tracker");
    reader.Describe("max_usd", {"Budget for this run, its subagents included; 0 = none."});
    const auto budget = reader.MaybeDouble("max_usd", /*min=*/0.0);
    reader.Finish();
    return budget;
}

std::optional<std::string> BudgetGate::Check(const agent::RoundGateRequest& request) {
    const double budget = ParseRunBudget(request.options).value_or(max_session_usd_.load());
    if (budget <= 0.0) return std::nullopt;

    if (!store_.available()) {
        return "the " + FormatCost(budget) +
               " budget cannot be checked: this server keeps no cost history (no plugin "
               "storage); run without a budget";
    }
    // The edge the request carries is authoritative and may be newer than the
    // index (the observer notes it on its own thread).
    index_.Note(request.session_id, request.parent_session_id);
    std::vector<std::string> members = index_.Subtree(request.root_session_id);
    if (std::find(members.begin(), members.end(), request.session_id) == members.end()) {
        members.push_back(request.session_id);
    }

    std::vector<TurnRecord> turns;
    // Held across the reads: a turn moving from the in-flight table into the
    // store (the observer's commit) is seen on one side, never on both.
    const auto commit = in_flight_.LockCommits();
    for (const auto& id : members) {
        SessionHistory history;
        try {
            history = store_.Load(id);
        } catch (const std::exception& error) {
            return "the " + FormatCost(budget) +
                   " budget cannot be checked: the cost history of session " + id +
                   " is unreadable (" + error.what() + "); run without a budget";
        }
        turns.insert(turns.end(), std::make_move_iterator(history.turns.begin()),
                     std::make_move_iterator(history.turns.end()));
        // The asking session's running turn from the request; any other turn
        // of it still in the table (its completion not processed yet) beside
        // it. Every other session's from the table alone.
        const bool asking = id == request.session_id;
        if (asking) {
            for (const auto& round : request.turn_rounds) turns.push_back(RecordOf(round));
        }
        auto live = asking ? in_flight_.Records(id, request.turn) : in_flight_.Records(id);
        turns.insert(turns.end(), std::make_move_iterator(live.begin()),
                     std::make_move_iterator(live.end()));
    }
    const auto resolve = [this](const std::string& model) { return rates_.Resolve(model); };
    const SessionTotals totals = Aggregate(request.root_session_id, "", turns, resolve);
    const std::string budget_text = FormatCost(budget);
    // Only what has no price at all refuses. A partial turn -- a failed one,
    // priced at what its rounds reported -- counts at that floor: what it
    // lacks is the failing request alone, the same one-response overshoot the
    // estimate below already allows. Refusing on it would end every later
    // round of a run after one rate-limited turn.
    if (totals.unpriced_turns > 0) {
        return "the " + budget_text + " budget cannot be checked: " +
               std::to_string(totals.unpriced_turns) +
               " turn(s) of this run have no price (a model missing from the price tables, or "
               "usage the backend did not report); add the model under cost-tracker's `rates`, "
               "or run without a budget";
    }
    const auto rate = rates_.Resolve(request.model);
    if (!rate) {
        return "the " + budget_text + " budget cannot be checked: model '" + request.model +
               "' has no price; add it under cost-tracker's `rates`, or run without a budget";
    }
    UsageRecord next;
    next.input_tokens = request.estimated_input_tokens;
    const double next_input = CostFor(*rate, next);
    if (totals.total_cost >= budget || totals.total_cost + next_input >= budget) {
        return "budget reached: " + FormatCost(totals.total_cost) + " of " + budget_text +
               " spent by this run (its subagents included); the next request would add about " +
               FormatCost(next_input) + " before its output";
    }
    return std::nullopt;
}

}  // namespace minimal::cost_tracker

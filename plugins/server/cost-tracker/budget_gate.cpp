#include "budget_gate.hpp"

#include <algorithm>
#include <exception>
#include <iterator>
#include <optional>
#include <set>
#include <string>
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
    record.provider = PricedProviderOf(round.provider);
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

RunBudget ParseRunBudget(const nlohmann::json& options) {
    if (options.is_null()) return {};
    config::Reader reader(options, "--plugin-option cost-tracker");
    reader.Describe("max_usd", {"Budget for this run, its subagents included; 0 = none."});
    reader.Describe("group_max_usd",
                    {"Budget for this run's group: every member's run, their subagents "
                     "included; 0 = none."});
    RunBudget budget;
    budget.max_usd = reader.MaybeDouble("max_usd", /*min=*/0.0);
    budget.group_max_usd = reader.MaybeDouble("group_max_usd", /*min=*/0.0);
    reader.Finish();
    return budget;
}

namespace {

// Which budget a verdict is about, in the words its refusal uses.
struct Scope {
    std::string budget;    // "the $5.0000 budget", "the group's $20.0000 budget"
    std::string spent_by;  // "this run (its subagents included)", ...
    std::string of;        // "of this run", "of this group"
    std::string fix;       // "run without a budget", ...
    // The stop codes (README "Stop codes"): reached, and cannot be checked.
    std::string code;
    std::string unchecked_code;
};

}  // namespace

std::optional<std::vector<TurnRecord>> BudgetGate::Spent(const std::vector<std::string>& sessions,
                                                         const agent::RoundGateRequest& request,
                                                         std::string& problem) const {
    std::vector<TurnRecord> turns;
    for (const auto& id : sessions) {
        SessionHistory history;
        try {
            history = store_.Load(id);
        } catch (const std::exception& error) {
            problem = "the cost history of session " + id + " is unreadable (" + error.what() + ")";
            return std::nullopt;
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
    return turns;
}

std::optional<agent::RoundRefusal> BudgetGate::Check(const agent::RoundGateRequest& request) {
    const RunBudget options = ParseRunBudget(request.options);
    const double run_budget = options.max_usd.value_or(max_session_usd_.load());
    const double group_budget = options.group_max_usd.value_or(0.0);
    if (run_budget <= 0.0 && group_budget <= 0.0) return std::nullopt;

    Scope run{"the " + FormatCost(run_budget) + " budget", "this run (its subagents included)",
              "of this run", "run without a budget", kRunBudgetCode, kRunBudgetUncheckedCode};
    Scope group{"the group's " + FormatCost(group_budget) + " budget", "", "of this group",
                "run without a group budget", kGroupBudgetCode, kGroupBudgetUncheckedCode};
    // `remedy`: what fixes it, offered before doing without the budget.
    const auto cannot = [](const Scope& scope, const std::string& why,
                           const std::string& remedy = {}) {
        return agent::RoundRefusal{scope.budget + " cannot be checked: " + why + "; " +
                                       (remedy.empty() ? scope.fix : remedy + ", or " + scope.fix),
                                   scope.unchecked_code};
    };

    if (!store_.available()) {
        return cannot(run_budget > 0.0 ? run : group,
                      "this server keeps no cost history (no plugin storage)");
    }
    // The edge the request carries is authoritative and may be newer than the
    // index (the observer notes it on its own thread).
    index_.Note(request.session_id,
                RollupParentOf(request.launched_by_session_id, request.depth));
    const auto with_asking = [&request](std::vector<std::string> sessions) {
        if (std::find(sessions.begin(), sessions.end(), request.session_id) == sessions.end()) {
            sessions.push_back(request.session_id);
        }
        return sessions;
    };
    // The index reads its sessions from plugin storage on first use: a
    // failure there is a budget that cannot be checked, said with its code.
    const auto subtree = [this](const std::string& root,
                                std::string& problem) -> std::optional<std::vector<std::string>> {
        try {
            return index_.Subtree(root);
        } catch (const std::exception& error) {
            problem = std::string("the session tree is unreadable (") + error.what() + ")";
            return std::nullopt;
        }
    };
    std::vector<std::string> run_sessions;
    if (run_budget > 0.0) {
        std::string problem;
        auto sessions = subtree(request.root_session_id, problem);
        if (!sessions) return cannot(run, problem);
        run_sessions = with_asking(std::move(*sessions));
    }

    // The group's sessions, looked up before the commit lock: the session
    // database and the index's lazy build are reads the observer's commit
    // must not wait on. A group that cannot be checked refuses only after the
    // run's own budget had its say: a run over its budget is refused for that.
    std::vector<std::string> group_sessions;
    std::optional<agent::RoundRefusal> group_unchecked;
    const auto collect_group = [&]() -> std::optional<agent::RoundRefusal> {
        if (!groups_.available()) {
            return cannot(group, "this server cannot tell which run group a run is in");
        }
        const auto info = groups_.group_of(request.root_session_id);
        if (!info) {
            return cannot(group, "this run is in no run group; start it with --group");
        }
        auto members = groups_.members(info->group_id);
        if (!members) {
            return cannot(group, "the members of group '" + info->name + "' cannot be listed");
        }
        if (std::find(members->begin(), members->end(), request.root_session_id) ==
            members->end()) {
            members->push_back(request.root_session_id);
        }
        std::set<std::string> seen;
        for (const auto& member : *members) {
            std::string problem;
            auto sessions = subtree(member, problem);
            if (!sessions) return cannot(group, problem);
            for (auto& id : *sessions) {
                if (seen.insert(id).second) group_sessions.push_back(std::move(id));
            }
        }
        group_sessions = with_asking(std::move(group_sessions));
        group.spent_by = "group '" + info->name + "' (" + std::to_string(members->size()) +
                         " run(s), their subagents included)";
        return std::nullopt;
    };
    if (group_budget > 0.0) group_unchecked = collect_group();

    const auto rate = rates_.Resolve(PricedProviderOf(request.provider), request.model);
    UsageRecord next;
    next.input_tokens = request.estimated_input_tokens;
    const RateResolver resolve = rates_.Resolver();
    const auto judge = [&](const Scope& scope, double budget,
                           const std::vector<TurnRecord>& turns)
        -> std::optional<agent::RoundRefusal> {
        const SessionTotals totals = Aggregate(request.root_session_id, "", turns, resolve);
        // Only what has no price at all refuses. A partial turn -- a failed
        // one, priced at what its rounds reported -- counts at that floor:
        // what it lacks is the failing request alone, the same one-response
        // overshoot the estimate below already allows. Refusing on it would
        // end every later round of a run after one rate-limited turn.
        if (totals.unpriced_turns > 0) {
            return cannot(scope,
                          std::to_string(totals.unpriced_turns) + " turn(s) " + scope.of +
                              " have no price (a model missing from the price tables, or usage "
                              "the backend did not report)",
                          "add the model under cost-tracker's `rates`");
        }
        if (!rate) {
            return cannot(scope, "model '" + request.model + "' has no price",
                          "add it under cost-tracker's `rates`");
        }
        const double next_input = CostFor(*rate, next);
        if (totals.total_cost >= budget || totals.total_cost + next_input >= budget) {
            return agent::RoundRefusal{
                std::string(&scope == &group ? "group budget reached: " : "budget reached: ") +
                    FormatCost(totals.total_cost) + " of " + FormatCost(budget) + " spent by " +
                    scope.spent_by + "; the next request would add about " +
                    FormatCost(next_input) + " before its output",
                scope.code};
        }
        return std::nullopt;
    };

    // Held across the reads: a turn moving from the in-flight table into the
    // store (the observer's commit) is seen on one side, never on both.
    const auto commit = in_flight_.LockCommits();
    if (run_budget > 0.0) {
        std::string problem;
        const auto turns = Spent(run_sessions, request, problem);
        if (!turns) return cannot(run, problem);
        if (auto refusal = judge(run, run_budget, *turns)) return refusal;
    }
    if (group_unchecked) return group_unchecked;
    if (group_budget > 0.0) {
        std::string problem;
        const auto turns = Spent(group_sessions, request, problem);
        if (!turns) return cannot(group, problem);
        if (auto refusal = judge(group, group_budget, *turns)) return refusal;
    }
    return std::nullopt;
}

}  // namespace minimal::cost_tracker

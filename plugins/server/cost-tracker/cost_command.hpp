#pragma once

// /cost -- token usage and estimated cost for this session, or a one-line
// summary per session with "/cost all", or every session's spend by local
// hour / day / ISO week / month with "/cost by <period> [N]" (spend.hpp).
// "/cost group" totals this session's run group, split by member (each with
// its subagents; group_spend.hpp).
// "/cost project" narrows to the sessions started in this session's project
// directory or under it -- all-time by model, or "/cost project by ..." per
// period (project_scope.hpp).
//
// A HarnessCommand that RunsBesideTurn: it touches no conversation state, so
// it may run beside a live turn (on the RPC layer's command pool). It reads the same
// store the observer writes and resolves prices through the same RateTable
// the update command refreshes -- three surfaces, one state, which is the
// tools-bash/checklist "a plugin owns the commands that touch its state"
// shape, minus the tool.
//
// The session's own report merges the running turn's finished provider
// rounds (in_flight.hpp), as the totals RPC does: the store is written once
// per turn, and a headless `minimal run` is ONE turn -- store-only, /cost said
// "no recorded cost yet" for the whole run.

#include <string>
#include <utility>
#include <vector>

#include "cost_model.hpp"
#include "cost_store.hpp"
#include "group_spend.hpp"
#include "in_flight.hpp"
#include "project_scope.hpp"
#include "spend.hpp"
#include "minimal/commands/command.hpp"

namespace minimal::cost_tracker {

std::string FormatCost(double usd);
// "$X" when every turn of the row was priced in full; ">= $X" when the priced
// turns sum to something but others could not be priced, or were priced from
// a partial count (the total is a floor);
// "?" when nothing at all was priced. A missing price is never "$0.0000" --
// the cost_view status segment's "cost?" rule, same honesty, table shape.
std::string CostCell(double cost, bool known);
std::string FormatTokens(std::int64_t tokens);
std::string FormatSessionTotals(const SessionTotals& totals);
// The bucket table, then the window's per-model table and total line.
std::string FormatSpend(const SpendReport& report);

class CostCommand : public commands::Command {
public:
    // `index` and `groups` answer /cost group; null or not available(), it
    // says the server cannot tell.
    CostCommand(CostStore& store, RateTable& rates, const InFlightUsage& in_flight,
                SpendClock clock = SpendClock::System(), StoredProjects stored_projects = {},
                SessionIndex* index = nullptr, GroupDirectory groups = {})
        : store_(store), rates_(rates), in_flight_(in_flight), clock_(std::move(clock)),
          stored_projects_(std::move(stored_projects)), index_(index),
          groups_(std::move(groups)) {}

    std::string_view Name() const override { return "cost"; }
    std::string_view Summary() const override {
        return "show token usage and estimated cost (this session, `all`, this run `group`, "
               "this `project`, or `by` period)";
    }
    std::string_view Usage() const override {
        return "/cost [all | group | [project] by hour|day|week|month [N] | project]";
    }
    bool RunsBesideTurn() const override { return true; }

    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs& args) override;

private:
    // `positional` starts at "by"; a null scope reports every session.
    commands::CommandResult ExecuteBy(const std::vector<std::string>& positional,
                                      ProjectScope* scope);
    commands::CommandResult ExecuteProject(commands::CommandContext& context,
                                           const std::vector<std::string>& positional);
    commands::CommandResult ExecuteGroup(commands::CommandContext& context);

    CostStore& store_;
    RateTable& rates_;
    const InFlightUsage& in_flight_;
    SpendClock clock_;
    StoredProjects stored_projects_;  // old blobs' projects
    SessionIndex* index_;
    GroupDirectory groups_;
};

}  // namespace minimal::cost_tracker

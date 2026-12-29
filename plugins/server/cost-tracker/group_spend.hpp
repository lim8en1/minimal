#pragma once

// Per-group cost: what a run group's members spent, each member counted with
// its whole subagent subtree. A group is the sessions one tool run produced
// (a review's planner, nodes and merger); its members are top-level sessions,
// and their subagents are their own sessions in the cost history, reached
// through the parent index (session_index.hpp).
//
// WHERE GROUPS COME FROM. Core's session-support service (`GroupOfSession`,
// `GroupMembers`), found when asked -- it is provided after plugins
// register. A host without it (a test harness, an embedded server) knows no
// groups: every group question answers "cannot say", which a report shows and
// the group budget refuses on (budget_gate.hpp).
//
// Readers: /cost group, the RPC's totals {"group": id}, and the budget gate's
// group_max_usd. The first two are lenient like every report (an unreadable
// history is skipped and counted); the gate is strict (budget_gate.cpp).

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cost_model.hpp"
#include "cost_store.hpp"
#include "in_flight.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "session_index.hpp"

namespace minimal::cost_tracker {

// The two group questions, as functions so a test can answer them.
struct GroupDirectory {
    // The run group of a TOP-LEVEL session (a subagent is in its root's);
    // nullopt when it is in none, or the host cannot say. Throws when the
    // host could not read it: the caller fails, it does not go ungrouped.
    std::function<std::optional<agent::SessionGroupInfo>(const std::string& session_id)> group_of;
    // The group's top-level members; nullopt for an unknown group or when
    // they cannot be listed -- never an empty list standing in for an error.
    std::function<std::optional<std::vector<std::string>>(const std::string& group_id)> members;

    // Whether the host answers group questions at all; unset = it does. Asked
    // per call: core's service is provided after plugins register.
    std::function<bool()> present;

    bool available() const { return group_of && members && (!present || present()); }
};

// Core's session-support service, found through `services` at each call.
// Null `services` gives a directory that is not available().
GroupDirectory SessionSupportGroups(const plugins::ServiceRegistry* services);

// `session_id`'s top-level session: itself, or the last of its ancestors.
std::string RootOf(SessionIndex& index, const std::string& session_id);

struct MemberSpend {
    std::string session_id;  // the member (a top-level session)
    SessionTotals totals;    // it and its subagents, running turns included
    bool includes_subagents = false;
    bool in_flight = false;
};

struct GroupSpend {
    std::string group_id;
    SessionTotals total;               // every member's, together
    std::vector<MemberSpend> members;  // most spend first
    int skipped_sessions = 0;          // unreadable histories, not counted
    bool in_flight = false;
};

// Every member's stored turns plus its sessions' running rounds, read under
// the in-flight table's commit lock (a turn committing counts once).
// Lenient: an unreadable history is logged, skipped and counted, and the
// member's and the group's cost are then floors (total_cost_known false).
GroupSpend CollectGroupSpend(const std::string& group_id, const std::vector<std::string>& members,
                             const CostStore& store, const InFlightUsage& in_flight,
                             SessionIndex& index, const RateResolver& resolve);

// The totals RPC's {"group"} body: the group's totals (TotalsAsJson's
// fields, session_id empty) plus "group_id", "in_flight",
// "skipped_sessions" and "members": [each member's totals with
// "includes_subagents" and "in_flight"].
nlohmann::json GroupSpendAsJson(const GroupSpend& spend);

// /cost group's text: the heading, the group's per-model table, then one line
// per member.
std::string FormatGroupSpend(const GroupSpend& spend, const agent::SessionGroupInfo& group);

}  // namespace minimal::cost_tracker

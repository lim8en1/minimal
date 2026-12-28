#pragma once

// The PluginCall dispatch target, provided as "cost-tracker.rpc" (see
// minimal/plugins/plugin_rpc.hpp for the convention). This is the UI data
// path: a TUI client-plugin view, a web frontend, or a script fetches cost
// state through the generic unary PluginCall RPC and reads plugin-defined
// JSON. Core transports and never interprets it.
//
// Methods (JSON in, JSON out):
//   totals {"session_id": "..."} -> the session's totals PLUS its whole
//                                   subagent subtree's (parent_session_id
//                                   closure; the "includes_subagents" field
//                                   marks when children merged) and the
//                                   sessions' in-flight mid-turn rounds
//                                   (see in_flight.hpp) merged in, so a
//                                   status line can move DURING a turn --
//                                   subagent runs included. (see TotalsToJson)
//   totals {"group": "<id>"}     -> the run group's total -- every member's
//                                   subtree, running rounds included -- with
//                                   "members": [each member's totals, most
//                                   spend first] (group_spend.hpp,
//                                   GroupSpendAsJson). Exactly one of
//                                   "session_id" and "group".
//   totals_many {"session_ids": [ids]}
//                                -> {"totals": {id: totals body}}: "totals"
//                                   {"session_id"} for each id at once (each
//                                   one's subtree and live rounds), for a
//                                   list of rows fetched as a page; an id
//                                   with nothing recorded is left out. At
//                                   most kMaxTotalsManySessions ids; each
//                                   blob is read once a call, under one
//                                   commit lock. Refused whole: no
//                                   "session_ids" array, more ids than the
//                                   cap, an entry that is not a non-empty
//                                   string (named by its index), or no
//                                   cost store.
//   list   {"project"?: dir}     -> {"sessions": [totals...]}   every session
//                                   (per-session, no roll-up)
//   spend  {"by": "hour"|"day"|"week"|"month", "last"?: N, "format"?:
//           "json"|"text", "project"?: dir}
//                                -> every session's stored turns (subagents
//                                   are their own sessions: counted once)
//                                   in N local-time buckets, oldest first,
//                                   empty ones included (spend.hpp; see
//                                   SpendAsJson). "text" answers /cost by's
//                                   table instead of JSON.
//   "project" (list, spend): an absolute directory; only sessions whose
//   project root is it or lies under it count (project_scope.hpp). Absent
//   or null: unscoped. The spend body echoes the directory with its
//   symlinks resolved -- what was matched ("" when unscoped).
//   refresh_rates {}             -> fetches every rate source's snapshot now;
//                                   same path as the startup auto-refresh;
//                                   `minimal plugin call cost-tracker
//                                   refresh_rates` from a shell.
//                                   Returns {"updated": N, "sources": [{"name",
//                                   "updated": N, "error"?}...], "fetched_at":
//                                   "...", "warning": "..."} or !ok with the
//                                   failure (every source down).
//
// Threading: Handle runs on gRPC handler threads, concurrently across calls;
// all state sits behind PluginStorage's per-call mutex, RateTable's own, and
// InFlightUsage's own.

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cost_model.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "group_spend.hpp"
#include "in_flight.hpp"
#include "project_scope.hpp"
#include "session_index.hpp"
#include "spend.hpp"
#include "minimal/plugins/plugin_rpc.hpp"

namespace minimal::cost_tracker {

nlohmann::json TotalsAsJson(const SessionTotals& totals);
std::string TotalsToJson(const SessionTotals& totals);
// The "spend" body: {"by", "currency", "buckets": [{"start", "end" (unix ms),
// "label", "turns", "unpriced_turns", "partial_turns", "cost", "cost_known"
// (false when either count is non-zero), the four token
// sums, "models": [totals' model rows]}...], "total": {the window, same
// fields minus start/end/label}, "current": {"hour"|"day"|"week"|"month":
// the bucket holding now}, "skipped_sessions", "project"}.
nlohmann::json SpendAsJson(const SpendReport& report);

class CostRpcService : public plugins::PluginRpcHandler {
public:
    // A null RateResolver renders costs as unknown rather than crashing --
    // the same degrade-not-crash rule as the store's null storage.
    CostRpcService(CostStore& store, RateTable& rates, const CostSettings& settings,
                   InFlightUsage& in_flight, SessionIndex& index,
                   SpendClock clock = SpendClock::System(), StoredProjects stored_projects = {},
                   GroupDirectory groups = {})
        : store_(store), rates_(rates), settings_(settings), in_flight_(in_flight),
          index_(index), clock_(std::move(clock)), stored_projects_(std::move(stored_projects)),
          groups_(std::move(groups)) {}

    plugins::PluginRpcHandler::Reply Handle(const std::string& method,
                                            std::string_view json_payload) override;

    // The "totals" body for `session_id` and its subagent subtree, with the
    // "includes_subagents"/"in_flight" flags; nullopt when nothing is
    // recorded (stored or live). Shared by the "totals" method and the push
    // hub (totals_hub.hpp). Corrupt member blobs are skipped and logged.
    std::optional<nlohmann::json> SubtreeTotals(const std::string& session_id);

private:
    // "totals" {"group": id}.
    Reply GroupTotals(const nlohmann::json& group);
    // "totals_many" {"session_ids": [...]}.
    Reply ManyTotals(const nlohmann::json& payload);
    // Each blob a call has read (nullopt: unreadable, skipped).
    using HistoryCache = std::unordered_map<std::string, std::optional<SessionHistory>>;
    // SubtreeTotals' body over `subtree` (named by the index before the
    // lock), the commit lock held by the caller; `loaded` (may be null)
    // shares the blobs between several ids' subtrees.
    std::optional<nlohmann::json> SubtreeBody(const std::string& session_id,
                                              const std::vector<std::string>& subtree,
                                              HistoryCache* loaded);
    // The store's blob; nullopt, logged, when it cannot be read.
    std::optional<SessionHistory> LoadOrSkip(const std::string& session_id);

    CostStore& store_;
    RateTable& rates_;
    const CostSettings& settings_;
    InFlightUsage& in_flight_;
    SessionIndex& index_;
    SpendClock clock_;  // "spend"'s now and local zone
    StoredProjects stored_projects_;  // old blobs' projects, for "project"
    GroupDirectory groups_;           // "totals" {"group"}
    SpendReportCache spend_cache_;  // the panel polls "spend"
};

}  // namespace minimal::cost_tracker

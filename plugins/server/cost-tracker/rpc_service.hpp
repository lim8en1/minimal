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
//                                   "skipped_sessions": subtree members whose
//                                   history could not be read; non-zero makes
//                                   "total_cost_known" false (a floor). When
//                                   nothing readable is left, refused as
//                                   unreadable -- never "no recorded cost".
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
//                                   with nothing recorded is left out, one
//                                   with nothing readable answers
//                                   {"session_id", "parent_session_id",
//                                   "skipped_sessions"} and no "turns". At
//                                   most kMaxTotalsManySessions ids; each
//                                   blob is read and folded once a call
//                                   (SubtreeTotalsMany). Refused whole: no
//                                   "session_ids" array, more ids than the
//                                   cap, an entry that is not a non-empty
//                                   string (named by its index), or no
//                                   cost store.
//   list   {"project"?: dir}     -> {"sessions": [totals...]}   every session
//                                   (per-session, no roll-up); under a
//                                   "project", also "unplaced_sessions": the
//                                   older histories the session database
//                                   could not place (left out)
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
// all state sits behind PluginStorage's per-call mutex, RateTable's own,
// InFlightUsage's own, and this service's fold memory's. refresh_rates runs
// one at a time: a second caller meanwhile is refused.

#include <cstdint>
#include <mutex>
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
// the bucket holding now}, "skipped_sessions", "project", "unplaced_sessions"
// (older histories a "project" scope could not place; 0 unscoped)}.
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
    // "includes_subagents"/"in_flight"/"skipped_sessions" fields; nullopt
    // when nothing is recorded (stored or live). Corrupt member blobs are
    // skipped, logged and counted; with nothing readable left the body has
    // no "turns" (see "totals" above).
    std::optional<nlohmann::json> SubtreeTotals(const std::string& session_id);

    // SubtreeTotals of each id, in order, from one pass: every subtree
    // member's history is loaded and folded once, however many of the ids'
    // subtrees hold it (a parent's holds its children's). Shared by
    // "totals_many" and the push hub (totals_hub.hpp), whose batch is a
    // session and its ancestors. Throws when the subtrees cannot be named.
    std::vector<std::optional<nlohmann::json>> SubtreeTotalsMany(
        const std::vector<std::string>& session_ids);

private:
    // "totals" {"group": id}.
    Reply GroupTotals(const nlohmann::json& group);
    // "totals_many" {"session_ids": [...]}.
    Reply ManyTotals(const nlohmann::json& payload);
    // One member's stored history, folded; nullopt when it cannot be read
    // (skipped, logged). A fold is remembered (folds_) while the session's
    // history and the rates stay as they were: a push per provider round
    // re-reads only the history its commit wrote.
    struct StoredMember {
        std::string parent_session_id;
        SessionTotals totals;
    };
    using StoredMembers = std::unordered_map<std::string, std::optional<StoredMember>>;
    StoredMembers FoldStored(const std::vector<std::string>& members, RateMemo& rate,
                             std::uint64_t rates_generation);
    struct FoldMemo {
        std::uint64_t session_generation = 0;  // CostStore::session_generation
        std::uint64_t rates_generation = 0;    // RateTable::generation
        std::optional<StoredMember> member;    // nullopt: the history was unreadable
    };
    void Remember(const std::string& id, FoldMemo memo);

    CostStore& store_;
    RateTable& rates_;
    const CostSettings& settings_;
    InFlightUsage& in_flight_;
    SessionIndex& index_;
    SpendClock clock_;  // "spend"'s now and local zone
    StoredProjects stored_projects_;  // old blobs' projects, for "project"
    GroupDirectory groups_;           // "totals" {"group"}
    SpendReportCache spend_cache_;  // the panel polls "spend"
    std::mutex folds_mtx_;          // folds_
    std::unordered_map<std::string, FoldMemo> folds_;  // at most kMaxRememberedFolds
    std::mutex refresh_mtx_;        // one refresh_rates at a time
};

}  // namespace minimal::cost_tracker

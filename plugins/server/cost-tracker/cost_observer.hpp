#pragma once

// Pushes every completed turn into the cost history, and every provider
// round into the in-flight (mid-turn) provisional total. The store is the
// authoritative ledger (written once per turn); in_flight.hpp is the live
// view the totals RPC merges on top so a RUNNING turn -- subagent runs
// included -- is visible before OnTurnCompleted lands. /cost, the .rpc
// service and the budget gate are read-only over the same store, so totals
// can never disagree with what was recorded.
//
// Observer contract (ARCHITECTURE.md "SessionObserver"): returns void,
// fire-and-forget, dispatched on the single ordered observer thread. The
// store's read-modify-write holds its per-storage writer lock, and
// dispatch ordering means a session's turns append in turn order and its
// rounds arrive before the turn's completion. InFlightUsage carries its own
// lock for the RPC-side readers; the observer thread never contends with
// itself.

#include "cost_store.hpp"
#include "in_flight.hpp"
#include "minimal/agent/session_observer.hpp"
#include "session_index.hpp"
#include "totals_hub.hpp"

namespace minimal::cost_tracker {

class CostSessionObserver : public agent::SessionObserver {
public:
    // Borrowed; process lifetime (plugins are never dlclosed). `index` and
    // `hub` may be null (tests exercising the ledger alone): the index then
    // learns edges only from its lazy build, and nothing is pushed.
    CostSessionObserver(CostStore& store, InFlightUsage& in_flight,
                        SessionIndex* index = nullptr, TotalsHub* hub = nullptr)
        : store_(store), in_flight_(in_flight), index_(index), hub_(hub) {}

    // A failed turn arrives with StopReason::Unknown, zero usage and its sum
    // marked partial -- the zero-usage shape, so it records as unpriced
    // rather than vanishing: the turn happened, its cost is simply unknown.
    // A turn that sent no request at all (zero usage, fully reported) billed
    // nothing and records nothing.
    void OnTurnCompleted(const agent::SessionInfo& info,
                         const agent::TurnSummary& summary) override;

    // Feeds the live view: one provider round answered inside a still-running
    // turn. The store is deliberately NOT touched here -- turn-granular
    // writes keep the ledger rewind-mappable; rounds live only in the
    // provisional in-flight total.
    void OnProviderRound(const agent::SessionInfo& info,
                         const agent::RoundUsage& round) override;
    // A billed call outside the rounds (the compaction summarizer): its own
    // record, priced at its model's rate -- never part of in_flight_, so the
    // totals count it once. Kept across a rewind: the call happened.
    void OnBilledCall(const agent::SessionInfo& info, const agent::BilledCall& call) override;

    // Drops the records the rewind discarded, so a retried turn is not counted
    // twice. Redo (truncated_to_seq < 0) is a no-op: which records the restored
    // tail maps to is unknowable here.
    void OnSessionRewound(const agent::SessionInfo& info,
                          std::int64_t truncated_to_seq) override;

    // A session cannot end mid-turn (the turn always completes or fails
    // first), and a completion whose record is stored clears its rounds; one
    // whose record could not be stored keeps them, so they count until here.
    // Either way nothing in flight outlives its session.
    void OnSessionEnded(const agent::SessionInfo& info) override;
    // The backstop when that end was dropped: the session's in-flight rounds
    // go with it. Its stored history stays, the spend record.
    void OnSessionDeleted(const std::string& session_id) override;

private:
    // Keeps the parent index current and wakes the push hub -- every hook
    // that changes a session's totals ends here.
    void Changed(const agent::SessionInfo& info);

    CostStore& store_;
    InFlightUsage& in_flight_;
    SessionIndex* index_;
    TotalsHub* hub_;
};

}  // namespace minimal::cost_tracker

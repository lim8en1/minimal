#pragma once

// Mid-turn provisional usage, keyed by session -- the "live" half of the
// status-line totals. The persistent CostStore is turn-granular ON PURPOSE
// (COST IS DERIVED: the observer's OnTurnCompleted is the sanctioned
// write-once summary), but a turn is many provider rounds, and a round can
// take seconds -- or minutes, when a spawned subagent is doing the work.
// OnProviderRound feeds the rounds here as they land, so the totals RPC can
// show usage while the turn is still running.
//
// LIFETIME IS EXACTLY ONE TURN. Rounds are kept per turn (RoundUsage::turn),
// and OnTurnCompleted clears that turn's alone: the authoritative record has
// just taken over, and keeping both would double-count. Per turn, because the
// observer queue can run behind: a turn's completion may still be queued while
// the next turn's rounds arrive, and clearing the whole session then would
// drop them. That also makes this state inherently transient -- it dies with
// the process, never reaches storage, and is not rewind-relevant (the rewind
// path only ever reshapes the store).
//
// THREADING. The observer thread writes; the totals RPC reads from gRPC
// threads. One mutex -- the data is a few small structs, contention is
// negligible, and the observer contract ("never wedge a turn") is honored by
// the lock being held for microseconds.

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "cost_model.hpp"
#include "minimal/agent/session_observer.hpp"

namespace minimal::cost_tracker {

class InFlightUsage {
public:
    // Adds one provider round to the session's provisional total. An
    // unreported round (estimated, or all zeros) contributes NO tokens but
    // marks the session's provisional sum partial, so a live total mixing
    // reported and unreported rounds renders as a floor (">= $X"), never a
    // partial figure dressed up as whole; with only unreported rounds there
    // is nothing to price, and it renders "?". (A turn record is partial
    // also when the turn FAILED -- a state these live rounds never see.)
    void RecordRound(const std::string& session_id, const agent::RoundUsage& round);

    // Drops a turn's provisional rounds on its completion, when the
    // authoritative record replaces them -- and every EARLIER turn's: turn
    // numbers increase, and dispatch is ordered, so an earlier turn's rounds
    // still here are ones whose completion was dropped (the observer queue
    // is bounded). Kept, they would count on top of that turn's stored
    // record for the rest of the session. Turn 0 (a turn that never ran)
    // drops nothing. Core numbers every round's turn from 1; rounds filed
    // under 0 would be kept until the session ends.
    void ClearTurn(const std::string& session_id, std::uint64_t turn);

    // Drops the session's provisional total, every turn's (session end).
    void Clear(const std::string& session_id);

    // The session's provisional rounds as synthetic TurnRecords, ready to
    // merge into Aggregate()'s input -- every turn's but `except_turn`'s (0
    // leaves none out: turns count from 1). Keyed per turn by provider and
    // model: a mid-turn /model switch keeps each round priced at its own rate. usage_partial
    // follows the fully-reported rule above; seq bounds carry the -1 sentinel
    // (this state is never stored, so the rewind classifier never sees it).
    std::vector<TurnRecord> Records(const std::string& session_id,
                                    std::uint64_t except_turn = 0) const;

    // Held by the observer across a turn's commit (the store append, then
    // Clear) and by a reader that sums the store and this table (the budget
    // gate), so the reader never sees a turn on both sides or on neither.
    std::unique_lock<std::mutex> LockCommits() const {
        return std::unique_lock<std::mutex>(commit_mtx_);
    }

private:
    struct ModelUsage {
        PricedProvider provider;  // its latest round's: the listing's price as it last stood
        llm::Usage usage;
        bool fully_reported = true;
    };
    // The provider (its entry's name, host and port), then the model id.
    using ModelKey = std::tuple<std::string, std::string, int, std::string>;
    mutable std::mutex mtx_;
    mutable std::mutex commit_mtx_;
    // session -> turn -> (provider, model).
    std::map<std::string, std::map<std::uint64_t, std::map<ModelKey, ModelUsage>>> sessions_;
};

}  // namespace minimal::cost_tracker

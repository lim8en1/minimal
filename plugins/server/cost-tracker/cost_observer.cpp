#include "cost_observer.hpp"

#include <chrono>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::cost_tracker {

void CostSessionObserver::OnTurnCompleted(const agent::SessionInfo& info,
                                          const agent::TurnSummary& summary) {
    // A turn that sent no request billed nothing: a prompt a turn gate
    // rejected, a turn a round gate stopped before its first request, one
    // cancelled before it. Zero usage that is fully reported means no round
    // at all -- a round reporting zeros marks the sum partial, and so does a
    // failure. Recorded, it would read as an unpriced turn, on which a budget
    // fails closed: one refused member would refuse its whole group for good.
    const auto& usage = summary.turn_usage;
    if (summary.turn_usage_fully_reported && usage.input_tokens == 0 &&
        usage.output_tokens == 0 && usage.cache_read_input_tokens == 0 &&
        usage.cache_creation_input_tokens == 0) {
        in_flight_.ClearTurn(info.session_id, summary.turn);
        Changed(info);
        return;
    }
    TurnRecord record;
    record.model = summary.model;
    record.provider = PricedProviderOf(summary.provider);
    record.at_unix_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    record.usage.input_tokens = summary.turn_usage.input_tokens;
    record.usage.output_tokens = summary.turn_usage.output_tokens;
    record.usage.cache_read_tokens = summary.turn_usage.cache_read_input_tokens;
    record.usage.cache_write_tokens = summary.turn_usage.cache_creation_input_tokens;
    // Priced whenever any round reported: those rounds were billed, and a
    // 500-round turn is not unknown because one round fell into the
    // zero-usage proxy gap (or because the turn failed after billing). A sum
    // that is not the whole turn is flagged partial -- the total becomes a
    // floor (">= $X"), never an exact figure. Only an all-zero turn stays
    // unpriced: its size is genuinely unknown.
    record.usage.usage_reported =
        summary.turn_usage.input_tokens > 0 || summary.turn_usage.output_tokens > 0 ||
        summary.turn_usage.cache_read_input_tokens > 0 ||
        summary.turn_usage.cache_creation_input_tokens > 0;
    record.usage.usage_partial = !summary.turn_usage_fully_reported;
    record.first_seq = summary.first_seq;
    record.last_seq = summary.last_seq;
    {
        // The append and the Clear below are one step to a budget check
        // (InFlightUsage::LockCommits) -- and only they: Changed() runs after
        // the lock is released, so a commit never waits on the index or the
        // push hub.
        const auto commit = in_flight_.LockCommits();
        try {
            store_.AppendTurn(info.session_id,
                              RollupParentOf(info.launched_by_session_id, info.depth),
                              info.project_root.string(),
                              record);
            // The turn's provisional rounds are now superseded by the
            // authoritative record: dropped, so the totals RPC never counts a
            // round twice (live view + turn record). This turn's alone: a
            // later turn's rounds may already be here.
            in_flight_.ClearTurn(info.session_id, summary.turn);
        } catch (const std::exception& error) {
            // Observers are plugin code; one failed append must never stop the
            // others or wedge the dispatch thread. The rounds stay: no record
            // holds this spend, so they count -- in the totals and in a budget
            // check -- until the session ends, like an earlier turn's whose
            // completion was dropped. Cleared, a budget would fail open.
            common::DefaultLogger().warn("cost-tracker: recording turn for session {} failed: {}",
                                         info.session_id, error.what());
        }
    }
    Changed(info);
}

void CostSessionObserver::OnBilledCall(const agent::SessionInfo& info,
                                       const agent::BilledCall& call) {
    TurnRecord record;
    record.model = call.model;
    record.provider = PricedProviderOf(call.provider);
    record.at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    record.usage.input_tokens = call.usage.input_tokens;
    record.usage.output_tokens = call.usage.output_tokens;
    record.usage.cache_read_tokens = call.usage.cache_read_input_tokens;
    record.usage.cache_write_tokens = call.usage.cache_creation_input_tokens;
    // The honesty rule: an estimated count is "unknown", never a price.
    record.usage.usage_reported =
        !call.usage_estimated &&
        (call.usage.input_tokens > 0 || call.usage.output_tokens > 0 ||
         call.usage.cache_read_input_tokens > 0 || call.usage.cache_creation_input_tokens > 0);
    // first_seq/last_seq stay -1: no transcript range, so a rewind keeps it.
    try {
        store_.AppendTurn(info.session_id,
                          RollupParentOf(info.launched_by_session_id, info.depth),
                          info.project_root.string(),
                          record);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("cost-tracker: recording a {} call for session {} failed: {}",
                                     call.purpose, info.session_id, error.what());
    }
    Changed(info);
}

void CostSessionObserver::OnProviderRound(const agent::SessionInfo& info,
                                          const agent::RoundUsage& round) {
    // No throw here to catch: the in-flight tracker's RecordRound allocates a
    // few small nodes, and one provisional round lost to a bad_alloc is
    // cosmetic. Everything fallible stays in OnTurnCompleted's path.
    in_flight_.RecordRound(info.session_id, round);
    Changed(info);
}

void CostSessionObserver::OnSessionRewound(const agent::SessionInfo& info,
                                           std::int64_t truncated_to_seq) {
    // Redo (truncated_to_seq < 0): the discarded tail came back, but which
    // stored records it maps to is unknowable here -- nothing to restore.
    if (truncated_to_seq < 0) return;
    try {
        SessionHistory history = store_.Load(info.session_id);
        if (history.turns.empty()) return;
        // RunRewind marks rows with seq >= truncated_to_seq discarded (the cut
        // lands ON the target user message; the transcript ends just before
        // it), so a turn is gone when its LAST row is at or past the cut.
        // Sentinel -1 records predate seq bookkeeping: unclassifiable, kept.
        std::vector<TurnRecord> kept;
        kept.reserve(history.turns.size());
        for (auto& turn : history.turns) {
            if (turn.last_seq < 0 || turn.last_seq < truncated_to_seq) {
                kept.push_back(std::move(turn));
            }
        }
        if (kept.size() == history.turns.size()) return;  // nothing past the cut
        history.turns = std::move(kept);
        store_.Save(info.session_id, history);
        Changed(info);
    } catch (const std::exception& error) {
        // Same observer contract as OnTurnCompleted: never wedge the dispatch
        // thread. /cost may over-report until the next successful rewind.
        common::DefaultLogger().warn("cost-tracker: applying rewind for session {} failed: {}",
                                     info.session_id, error.what());
    }
}

void CostSessionObserver::OnSessionEnded(const agent::SessionInfo& info) {
    // A session never ends mid-turn, so this normally finds nothing -- but a
    // provisional total outliving its session would be a slow leak keyed by
    // dead ids.
    in_flight_.Clear(info.session_id);
    // The live totals just lost what the table held: tell the subscribers.
    Changed(info);
}

void CostSessionObserver::OnSessionDeleted(const std::string& session_id) {
    // The backstop for an end notification that was dropped (the observer
    // queue is bounded): no provisional total outlives a session that can
    // never be reopened. The stored history stays -- it is the spend record
    // (cost_store.hpp "LIFETIME").
    in_flight_.Clear(session_id);
    // What the table held is gone from the live totals, the ancestors' too.
    if (hub_ != nullptr) hub_->MarkDirty(session_id);
}

void CostSessionObserver::Changed(const agent::SessionInfo& info) {
    if (index_ != nullptr) index_->Note(info.session_id, RollupParentOf(info.launched_by_session_id, info.depth));
    if (hub_ != nullptr) hub_->MarkDirty(info.session_id);
}

}  // namespace minimal::cost_tracker

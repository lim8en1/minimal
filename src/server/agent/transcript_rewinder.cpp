#include "minimal/agent/transcript_rewinder.hpp"

#include <algorithm>
#include <exception>
#include <utility>
#include <vector>

#include "minimal/agent/injection_queue.hpp"
#include "minimal/agent/policy.hpp"

namespace minimal::agent {

bool IsRewindTarget(const session::StoredMessage& stored) {
    return IsUserTextMessage(stored.message);
}

RewindOutcome TranscriptRewinder::Rewind(std::int64_t target_seq) {
    // Validation reads through the reader, which already filters discarded
    // rows: a rewound-away position comes back as absent and is refused --
    // there is no rewinding into a discarded branch.
    const auto target = reader_.LoadMessage(session_id_, target_seq);
    if (!target || !IsRewindTarget(*target)) {
        return RewindOutcome::Refused("rewind target " + std::to_string(target_seq) +
                                      " is not an active user message");
    }
    // /clear wins: a rewind cuts the view, and the view no longer has what
    // came before the clear. Refused, not clamped -- landing somewhere other
    // than the message the user picked would be a surprise either way.
    if (const auto cleared = loop_.ClearedBefore(); cleared && target_seq < *cleared) {
        return RewindOutcome::Refused("cannot rewind to a message before /clear");
    }
    return CutBefore(target_seq);
}

RewindOutcome TranscriptRewinder::StepBack() {
    // Newest first, through the reader, so discarded rows are already gone: a
    // repeated step walks back one assistant message at a time.
    // The scan stops at the last /clear: a reply before it is not in the view.
    const auto cleared = loop_.ClearedBefore();
    std::optional<std::int64_t> before;
    while (true) {
        const auto page = reader_.GetMessages(session_id_, before, kStepBackScanPageSize);
        for (const auto& stored : page.messages) {
            if (cleared && stored.seq < *cleared) {
                return RewindOutcome::Refused("nothing to step back since /clear");
            }
            if (stored.message.role == llm::Role::Assistant) return CutBefore(stored.seq);
        }
        if (!page.has_more || page.messages.empty()) break;
        before = page.messages.back().seq;
    }
    return RewindOutcome::Refused("nothing to step back: no model reply in the transcript");
}

RewindOutcome TranscriptRewinder::CutBefore(std::int64_t target_seq) {
    // Everything that can fail on a READ happens before the cut: the rebuilt
    // working set is loaded (and trimmed to the kept prefix) first, so a
    // failed load refuses the rewind with the durable transcript untouched
    // instead of reporting "refused" for a cut that already happened. Rows
    // are moved out, never copied -- a long transcript is the case here.
    const auto boundary = loop_.CheckpointBoundary();
    const bool rebuild = boundary.has_value() && target_seq <= *boundary;
    std::vector<session::StoredMessage> kept_rows;
    if (rebuild) {
        // The kept prefix within the view: rows before the last /clear stay
        // out of it, as they were before the cut.
        // Paged down from the cut, not LoadAll: what lies past it is being
        // discarded, and a long tail would be decoded only to be dropped.
        // Descending pages bound every read by the cut exactly (before_seq is
        // exclusive), so no row at or past it is ever decoded.
        const std::int64_t first_kept = loop_.ClearedBefore().value_or(0);
        std::vector<std::vector<session::StoredMessage>> pages;
        std::int64_t before = target_seq;
        bool done = false;
        while (!done) {
            // No wider than the seqs left above the /clear boundary, so a page
            // reaches below it only across discarded seqs.
            if (before <= first_kept) break;
            const std::int64_t left = before - first_kept;
            auto page = reader_.GetMessages(
                session_id_, before,
                static_cast<int>(std::min<std::int64_t>(kRewindPrefixPageSize, left)));
            if (page.messages.empty()) break;
            std::vector<session::StoredMessage> rows;
            for (auto& row : page.messages) {   // descending
                if (row.seq < first_kept) {
                    done = true;
                    break;
                }
                rows.push_back(std::move(row));
            }
            if (!rows.empty()) before = rows.back().seq;
            pages.push_back(std::move(rows));
            if (!page.has_more) break;
        }
        for (auto page = pages.rbegin(); page != pages.rend(); ++page) {
            for (auto row = page->rbegin(); row != page->rend(); ++row) {
                kept_rows.push_back(std::move(*row));
            }
        }
    }
    store_.SetDiscardedAfter(target_seq);

    // TWO memory halves, decided by the checkpoint boundary. Above it, the
    // summary still describes only kept turns and the working set is truncated
    // in place. At or below it, the summary over-covers turns that did not
    // happen -- and dropping it wholesale would also lose the still-active
    // turns BELOW the cut that it summarized, so the working set is rebuilt
    // from the store's active prefix. The over-covering checkpoint already
    // went inactive with the cut (SetDiscardedAfter, one transaction); the
    // clear below also retires older ones, so a resume rebuilds the same full
    // prefix this live loop now holds. Best-effort, like every checkpoint
    // write: a failed clear leaves only checkpoints that still describe kept
    // turns, never a stale summary.
    if (rebuild) {
        const std::int64_t first_seq = kept_rows.empty() ? 0 : kept_rows.front().seq;
        std::vector<llm::Message> messages;
        messages.reserve(kept_rows.size());
        for (auto& stored : kept_rows) messages.push_back(std::move(stored.message));
        try {
            store_.ClearCompactionCheckpoint();
        } catch (const std::exception& error) {
            logger_.warn("session {}: failed to clear compaction checkpoint: {}", session_id_,
                         error.what());
        }
        loop_.ReseedFromStore(std::move(messages), first_seq);
    } else {
        loop_.TruncateAfter(target_seq);
    }

    RewindOutcome outcome;
    outcome.truncated_to_seq = target_seq;
    // The active transcript now ends just before the target; -1 when the
    // target was seq 0.
    outcome.active_last_seq = target_seq - 1;
    return outcome;
}

RewindOutcome TranscriptRewinder::Redo() {
    // The range to restore is computed BEFORE the unmark: it is the active
    // rows above the current tail, and after the unmark they are active rows
    // too -- indistinguishable from what was never discarded.
    // /clear wins: what a rewind cut away before the clear is pre-clear
    // content, so restoring it would undo the clear. The next append reclaims
    // it; until then there is nothing to redo.
    if (loop_.DiscardedPredateClear()) return RewindOutcome::Refused("nothing to redo since /clear");
    const std::int64_t pre_active_last = reader_.ActiveLastSeq(session_id_);
    const std::int64_t restored = store_.UnmarkDiscarded();
    if (restored == 0) {
        // Either nothing was ever discarded or the fork already reclaimed it.
        // Both mean the same thing to the user: there is no branch to go back
        // to.
        return RewindOutcome::Refused("nothing to redo");
    }

    // The restored rows join the working set WITHOUT being re-appended -- the
    // resume seed's shape, applied to a live loop. LoadAfter reads the
    // just-restored rows; they are active again. A read that fails AFTER the
    // unmark takes the unmark back: left restored, the store would run ahead
    // of a working set that is still cut, the next append would land past
    // rows the model never sees, and the refusal the caller reports would
    // claim nothing changed.
    std::vector<session::StoredMessage> rows;
    try {
        rows = reader_.LoadAfter(session_id_, pre_active_last);
    } catch (...) {
        try {
            store_.SetDiscardedAfter(pre_active_last + 1);
        } catch (const std::exception& error) {
            logger_.warn("session {}: a failed redo could not be taken back: {}", session_id_,
                         error.what());
        }
        throw;
    }
    // From the rows just read, not a second read after them: one more store
    // round-trip that could fail would report a redo that already happened.
    const std::int64_t active_last = rows.empty() ? pre_active_last : rows.back().seq;
    if (!rows.empty()) {
        const std::int64_t first_seq = rows.front().seq;
        std::vector<llm::Message> messages;
        messages.reserve(rows.size());
        for (auto& stored : rows) messages.push_back(std::move(stored.message));
        loop_.RestorePersisted(std::move(messages), first_seq);
    }

    RewindOutcome outcome;
    outcome.truncated_to_seq = -1;
    outcome.active_last_seq = active_last;
    return outcome;
}

}  // namespace minimal::agent

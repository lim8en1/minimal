#pragma once

// The loop's WORKING SET: the in-memory conversation the provider is sent, and
// the bookkeeping that ties it to the durable transcript. Distinct from the
// store on purpose -- compaction folds the working set into [summary + tail]
// while the store keeps every message, and /clear drops the working set and
// leaves scrollback whole.
//
// Invariant the seq arithmetic rests on: the working set's PERSISTED portion is
// a contiguous suffix of the store's active transcript. `first_persisted_seq`
// is where that suffix starts in the store's seq space, and `head_is_summary`
// says the first message is the synthetic summary (it exists only in memory).
// Appends land at the END of both, so Append is the only place the boundary
// moves forward.
//
// Worker-thread only, like everything on the loop but the injection queue.

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "minimal/llm/message.hpp"
#include "minimal/llm/token_accounting.hpp"
#include "minimal/session/history_store.hpp"

namespace minimal::agent {

enum class UnansweredTail { kNone, kUserText, kNotice };

class WorkingHistory {
public:
    // `history` / `first_persisted_seq` / `head_is_summary` are a resume seed
    // (empty for a fresh session).
    WorkingHistory(session::HistoryStore& store, std::vector<llm::Message> history,
                   std::optional<std::int64_t> first_persisted_seq, bool head_is_summary);

    // READ-ONLY on purpose: every write goes through a method below, so the
    // running byte count (estimated_tokens) can never drift from the contents.
    // The reference stays valid for the object's life.
    const std::vector<llm::Message>& messages() const { return messages_; }

    // bytes/4 over the working set (estimate_tokens(messages()), kept as a
    // running total). O(1): the per-round request build and the compaction
    // check used to re-walk the whole history -- every tool input's JSON
    // included -- two or three times per provider round.
    std::int64_t estimated_tokens() const;

    // A tool round's [assistant, results] pair, ALREADY persisted by the
    // caller's AppendRound transaction: memory only.
    void CommitRound(llm::Message assistant, llm::Message results);

    // In-place rewrite (compaction's [summary + tail] rebuild, the
    // oversized-result elision). The running count is recomputed afterwards.
    template <typename Fn>
    decltype(auto) MutateInPlace(Fn&& fn) {
        struct Recounter {
            WorkingHistory& self;
            ~Recounter() { self.Recount(); }
        } recount{*this};
        return std::forward<Fn>(fn)(messages_);
    }

    std::optional<std::int64_t>& first_persisted_seq() { return first_persisted_seq_; }
    const std::optional<std::int64_t>& first_persisted_seq() const { return first_persisted_seq_; }
    bool& head_is_summary() { return head_is_summary_; }
    bool head_is_summary() const { return head_is_summary_; }
    llm::TokenAccumulator& tokens() { return tokens_; }
    const llm::TokenAccumulator& tokens() const { return tokens_; }

    // Persists `message` (with `attribution` for assistant rows) and then adds it
    // to the working set. Store first: a failed append must leave memory
    // untouched, or the two would disagree about what happened.
    void Append(llm::Message message, std::optional<int> output_tokens,
                const session::MessageAttribution& attribution);

    // The seq a compaction checkpoint would record as "covers everything up to
    // here": the persisted messages the summary head stands in for end just
    // before first_persisted_seq. nullopt when there is no summary head.
    std::optional<std::int64_t> CheckpointBoundary() const {
        if (head_is_summary_ && first_persisted_seq_.has_value()) return *first_persisted_seq_ - 1;
        return std::nullopt;
    }

    // What follows the model's last word, read over the trailing User messages
    // that are not a tool round's results (those answer the model's own calls).
    // kUserText: a human prompt among them (steering); kNotice: only
    // machine-written ones (a background task's or non-blocking subagent's
    // <task-result>, an external signal). A turn's final flush appends both
    // after the model's last reply, where nothing answers them.
    UnansweredTail Unanswered() const;

    // Strips ThinkingBlocks from messages [first, last).
    void DropThinking(std::size_t first, std::size_t last);

    // /clear: the working set and its seq mapping and token estimate go; the
    // durable transcript is not touched. Records where the cleared view ends
    // (cleared_before) for the rewind path.
    void Clear();

    // /clear wins over rewind and redo: every stored row with seq below this
    // predates the last /clear, so no rewind, step back or rebuild brings it
    // back into the view. nullopt when this loop never cleared (a resume
    // loads the whole active transcript: the line is not persisted).
    std::optional<std::int64_t> cleared_before() const { return cleared_before_; }
    // A rewind's discarded tail left when /clear ran is pre-clear content too:
    // true until the next append reclaims it (the fork), so a redo in between
    // is refused rather than restoring the cleared view.
    bool discarded_predate_clear() const { return discarded_predate_clear_; }

    enum class TruncateResult { kNothingToTruncate, kUnmapped, kTruncated };
    // Memory half of a rewind ABOVE the compaction boundary: drops every message
    // from `target_seq` on. kUnmapped means the set has no mapping to seq space
    // -- no persisted portion, a summary head alone included (defensive;
    // callers validate against the store first). A target at or past the set's
    // end removes nothing: kNothingToTruncate.
    TruncateResult TruncateAfter(std::int64_t target_seq);

    // Memory half of a rewind AT or below the boundary: the set is rebuilt from
    // the store's active prefix, no summary head.
    void Reseed(std::vector<llm::Message> rows, std::int64_t first_seq);

    // Redo: appends rows the store already holds (they are NOT re-persisted).
    // False when `rows` is empty.
    bool Restore(std::vector<llm::Message> rows, std::int64_t first_seq);

private:
    void Recount();

    session::HistoryStore& store_;
    std::vector<llm::Message> messages_;
    std::int64_t history_bytes_ = 0;  // estimate_bytes(messages_), maintained
    std::optional<std::int64_t> first_persisted_seq_;
    bool head_is_summary_ = false;
    llm::TokenAccumulator tokens_;
    std::optional<std::int64_t> cleared_before_;
    bool discarded_predate_clear_ = false;
};

}  // namespace minimal::agent

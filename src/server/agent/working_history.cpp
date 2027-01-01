#include "minimal/agent/working_history.hpp"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <span>
#include <variant>

#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/injection_queue.hpp"
#include "minimal/llm/turn_notices.hpp"

namespace minimal::agent {

WorkingHistory::WorkingHistory(session::HistoryStore& store, std::vector<llm::Message> history,
                               std::optional<std::int64_t> first_persisted_seq,
                               bool head_is_summary)
    : store_(store),
      messages_(std::move(history)),
      first_persisted_seq_(first_persisted_seq),
      head_is_summary_(head_is_summary) {
    Recount();
}

void WorkingHistory::Recount() { history_bytes_ = estimate_bytes(messages_); }

std::int64_t WorkingHistory::estimated_tokens() const {
    // Debug builds prove the running total against a full walk: a write that
    // bypassed the methods here would surface as an assert, not as a quietly
    // wrong compaction trigger.
    assert(history_bytes_ == estimate_bytes(messages_));
    return EstimatedTokensFromBytes(history_bytes_);
}

void WorkingHistory::CommitRound(llm::Message assistant, llm::Message results) {
    discarded_predate_clear_ = false;  // its AppendRound reclaimed any discarded tail
    history_bytes_ += estimate_bytes(std::span(&assistant, 1)) + estimate_bytes(std::span(&results, 1));
    messages_.push_back(std::move(assistant));
    messages_.push_back(std::move(results));
}

void WorkingHistory::Append(llm::Message message, std::optional<int> output_tokens,
                            const session::MessageAttribution& attribution) {
    store_.Append(message, output_tokens, attribution);
    discarded_predate_clear_ = false;  // the append reclaimed any discarded tail
    // The persisted suffix gains its first member. Appends land at the END of
    // both the working set and the store, so this is the only place the boundary
    // can move forward.
    if (!first_persisted_seq_.has_value()) {
        first_persisted_seq_ = store_.last_appended_seq();
    }
    history_bytes_ += estimate_bytes(std::span(&message, 1));
    messages_.push_back(std::move(message));
}

namespace {

// A User row the loop wrote to steer its own next request (<final-round>,
// <turn-end>), or one with no text at all.
bool IsLoopReminder(const llm::Message& message) {
    const std::string text = llm::TextOf(message);
    return text.empty() || text.starts_with(common::kFinalRoundTag) ||
           text.starts_with(common::kTurnEndTag);
}

}  // namespace

UnansweredTail WorkingHistory::Unanswered() const {
    // Every trailing message, not just the last: a task result flushed after
    // a steering message must not hide the prompt behind it.
    UnansweredTail tail = UnansweredTail::kNone;
    for (auto it = messages_.rbegin(); it != messages_.rend(); ++it) {
        if (it->role != llm::Role::User) break;
        const bool tool_results =
            std::any_of(it->content.begin(), it->content.end(), [](const llm::ContentBlock& b) {
                return std::holds_alternative<llm::ToolResultBlock>(b);
            });
        if (tool_results) break;
        if (IsUserTextMessage(*it)) return UnansweredTail::kUserText;
        // The loop's own round reminders and an empty row are owed nothing:
        // a reminder left last by a failed or cancelled request must not
        // wake a turn the loop asked for itself.
        if (IsLoopReminder(*it)) continue;
        tail = UnansweredTail::kNotice;
    }
    return tail;
}

void WorkingHistory::DropThinking(std::size_t first, std::size_t last) {
    for (std::size_t i = first; i < last && i < messages_.size(); ++i) {
        auto& blocks = messages_[i].content;
        blocks.erase(std::remove_if(blocks.begin(), blocks.end(),
                                    [](const llm::ContentBlock& block) {
                                        return std::holds_alternative<llm::ThinkingBlock>(block);
                                    }),
                     blocks.end());
    }
    Recount();
}

void WorkingHistory::Clear() {
    messages_.clear();
    history_bytes_ = 0;
    // The occupancy estimate goes with the history it described: a token count
    // that outlives its messages is the sort of thing a later change trips over,
    // and the compaction trigger reads it.
    tokens_ = llm::TokenAccumulator{};
    first_persisted_seq_.reset();
    head_is_summary_ = false;
    // The active tail's successor: what is appended from here on is the
    // cleared view, and a rewind's not-yet-reclaimed tail (seqs above the
    // active tail) is older than this clear, hence the flag.
    cleared_before_ = store_.last_appended_seq() + 1;
    discarded_predate_clear_ = true;
    // Not the store. Compaction established that the in-memory working set and
    // the durable transcript are different things; /clear drops the first and
    // leaves scrollback whole.
}

WorkingHistory::TruncateResult WorkingHistory::TruncateAfter(std::int64_t target_seq) {
    // Nothing in memory to truncate. Reachable legitimately: a second rewind
    // after one to the transcript's start left the working set empty, and the
    // durable marks are still the Session's to make.
    if (messages_.empty()) return TruncateResult::kNothingToTruncate;
    // A summary head alone maps nothing: seq arithmetic needs the persisted
    // portion's start, and base 0 would erase from a made-up index.
    if (!first_persisted_seq_.has_value()) return TruncateResult::kUnmapped;
    // Index of the first message that must go. The contiguous-suffix invariant
    // makes this arithmetic exact: the persisted portion starts at
    // first_persisted_seq_, and the synthetic summary (when present) sits one
    // slot above the arithmetic.
    const std::int64_t base = *first_persisted_seq_;
    const std::int64_t signed_idx = target_seq - base + (head_is_summary_ ? 1 : 0);
    // A rewind to the transcript's very start leaves the working set empty.
    const std::size_t idx = static_cast<std::size_t>(std::max<std::int64_t>(signed_idx, 0));
    // A target at or past the working set's end removes nothing (callers
    // validate against the store, but an erase from past end() is UB).
    if (idx >= messages_.size()) return TruncateResult::kNothingToTruncate;
    messages_.erase(messages_.begin() + static_cast<long>(idx), messages_.end());
    Recount();
    if (messages_.empty()) {
        // An empty set has no persisted portion to be contiguous with, and the
        // next append establishes it. The summary flag goes with it: an empty
        // set has no synthetic head, and leaving it set would make the next
        // compaction subtract a phantom summary.
        first_persisted_seq_.reset();
        head_is_summary_ = false;
    }
    return TruncateResult::kTruncated;
}

void WorkingHistory::Reseed(std::vector<llm::Message> rows, std::int64_t first_seq) {
    messages_ = std::move(rows);
    Recount();
    first_persisted_seq_ =
        messages_.empty() ? std::nullopt : std::optional<std::int64_t>(first_seq);
    head_is_summary_ = false;
}

bool WorkingHistory::Restore(std::vector<llm::Message> rows, std::int64_t first_seq) {
    if (rows.empty()) return false;
    if (!first_persisted_seq_.has_value()) {
        // No persisted portion: the working set was rewound to the
        // transcript's start (empty), or holds only a summary head (the
        // direct-API shape). The restored rows ARE the persisted portion now;
        // a summary head stays the head, as Append keeps it.
        first_persisted_seq_ = first_seq;
        if (messages_.empty()) head_is_summary_ = false;
    }
    history_bytes_ += estimate_bytes(rows);
    messages_.insert(messages_.end(), std::make_move_iterator(rows.begin()),
                     std::make_move_iterator(rows.end()));
    return true;
}

}  // namespace minimal::agent

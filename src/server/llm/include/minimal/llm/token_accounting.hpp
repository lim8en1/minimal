#pragma once

#include <cstdint>

#include "minimal/llm/types.hpp"

namespace minimal::llm {

// Context occupancy (the compaction trigger) is the LAST turn's
// input+cache+output, never a running sum across turns: each turn's input_tokens
// already contains the whole history (cache tokens excluded -- providers report
// those separately; see context_occupancy), so summing would double-count
// quadratically and fire compaction far too early.
std::int64_t context_occupancy(const Usage& last_turn);

// What the model actually RECEIVED in one request: input + cache read +
// cache creation, without the response's output. Output is not context the
// next request necessarily carries -- reasoning tokens are counted there and
// never replayed (chat-completions drops thinking, Anthropic strips earlier
// turns') -- so this is the figure that grows with the conversation and the
// one shown beside a compaction's estimates. The trigger keeps the larger
// context_occupancy: over-counting is the safe direction for it.
std::int64_t request_context_tokens(const Usage& usage);

// True when the backend reported anything at all. Some OpenAI-compatible
// proxies report an all-zero Usage; that is the known gap a caller-side
// fallback estimate (bytes/4) exists to paper over -- this predicate is the
// single place that decides "reported" so the estimate, the honesty rule in
// cost accounting, and the wire flag cannot disagree about it.
bool ReportedUsage(const Usage& usage);

struct CumulativeTotals {
    std::int64_t total_output_tokens = 0;
    std::int64_t total_input_tokens = 0;
};

class TokenAccumulator {
public:
    void RecordTurn(const Usage& turn);
    // Seeds ONLY the last-turn occupancy, never the cumulative totals: resume
    // uses it to tell the compaction trigger how big the loaded working history
    // roughly is, before any provider call has reported real usage. The
    // cumulative totals are genuinely additive quantities, and a synthetic
    // estimate must not pollute them.
    void SeedOccupancy(std::int64_t estimated_input_tokens);
    CumulativeTotals cumulative() const { return cumulative_; }
    std::int64_t last_occupancy() const { return context_occupancy(last_turn_); }
    // The last turn's raw input_tokens field, unclamped: the backend's
    // uncached portion for a reported turn, the estimate after SeedOccupancy,
    // 0 before either. Not "how big is the context": that is
    // last_reported_context() (the backend's count only) or last_occupancy().
    std::int64_t last_input_tokens() const { return last_turn_.input_tokens; }
    // request_context_tokens of the last REPORTED request; 0 when the last
    // figure is a seeded estimate or nothing was reported, so a caller never
    // passes an estimate off as the backend's count. Not last_occupancy()
    // (output included, seeded estimates passed through), which is what the
    // trigger and CompactionRequest::last_reported_input_tokens read.
    std::int64_t last_reported_context() const {
        return last_turn_seeded_ ? 0 : request_context_tokens(last_turn_);
    }

private:
    CumulativeTotals cumulative_;
    Usage last_turn_;
    bool last_turn_seeded_ = false;
};

}  // namespace minimal::llm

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
// proxies report an all-zero Usage; that is the known gap the token counter
// fills in for (the round's figure is then the count, flagged estimated) --
// this predicate is the single place that decides "reported" so the count,
// the honesty rule in cost accounting, and the wire flag cannot disagree
// about it.
bool ReportedUsage(const Usage& usage);

struct CumulativeTotals {
    std::int64_t total_output_tokens = 0;
    std::int64_t total_input_tokens = 0;
};

class TokenAccumulator {
public:
    void RecordTurn(const Usage& turn);
    // Forgets the last turn's report, never the cumulative totals: it
    // described a working set that has since been rewritten (a fold, an
    // elision, a rewind) or a round that reported nothing. The context is
    // then the token counter's to say (ContextMeter) until the next report.
    void ForgetLast();
    CumulativeTotals cumulative() const { return cumulative_; }
    std::int64_t last_occupancy() const { return context_occupancy(last_turn_); }
    // request_context_tokens of the last reported request; 0 when nothing
    // was reported since the last ForgetLast. Not last_occupancy() (output
    // included), which is what the trigger reads.
    std::int64_t last_reported_context() const { return request_context_tokens(last_turn_); }

private:
    CumulativeTotals cumulative_;
    Usage last_turn_;
};

}  // namespace minimal::llm

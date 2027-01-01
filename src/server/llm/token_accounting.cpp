#include "minimal/llm/token_accounting.hpp"

#include <algorithm>

namespace minimal::llm {

std::int64_t context_occupancy(const Usage& last_turn) {
    // Cache tokens ARE context: providers report input_tokens as the UNCACHED
    // portion (Anthropic's semantics, which provider-openai's ParseUsage now
    // normalizes to), so occupancy must add back what was served from / written
    // to the prompt cache or status-bar "used" and the compaction trigger
    // under-count cached sessions. Fields are clamped at zero: a provider that
    // reports a negative value (a sentinel, a misparse, a hostile gateway)
    // must not LOWER occupancy below reality -- the trigger compares
    // occupancy < threshold, so negative usage would silently disable
    // compaction for the whole session.
    return request_context_tokens(last_turn) + std::max<std::int64_t>(last_turn.output_tokens, 0);
}

std::int64_t request_context_tokens(const Usage& usage) {
    // Clamped like context_occupancy, for the same reason.
    return std::max<std::int64_t>(usage.input_tokens, 0) +
           std::max<std::int64_t>(usage.cache_read_input_tokens, 0) +
           std::max<std::int64_t>(usage.cache_creation_input_tokens, 0);
}

bool ReportedUsage(const Usage& usage) {
    return usage.input_tokens > 0 || usage.output_tokens > 0 ||
           usage.cache_read_input_tokens > 0 || usage.cache_creation_input_tokens > 0;
}

void TokenAccumulator::RecordTurn(const Usage& turn) {
    cumulative_.total_output_tokens += turn.output_tokens;
    cumulative_.total_input_tokens += turn.input_tokens;
    last_turn_ = turn;
}

// No cumulative bookkeeping, deliberately -- see the header.
void TokenAccumulator::ForgetLast() { last_turn_ = Usage{}; }

}  // namespace minimal::llm

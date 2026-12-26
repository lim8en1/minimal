#include "minimal/agent/retry_policy.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <thread>

#include "minimal/common/policy.hpp"
#include "minimal/common/http_status.hpp"

namespace minimal::agent {

std::chrono::milliseconds RetryPolicy::BackoffDelay(
    int attempt, std::optional<std::chrono::milliseconds> retry_after) {
    std::chrono::milliseconds delay{0};
    if (base_delay_.count() > 0) {
        // Exponential with EQUAL jitter: half the ceiling fixed, half random.
        // Jitter matters even for one local user -- several sessions that
        // failed against the same backend would otherwise retry in lockstep
        // forever -- but full jitter (drawing from [0, ceiling]) can legally
        // return zero, which makes "the retry waited" unassertable in a
        // single run and leaves a real 429 answered immediately every so
        // often. Half the ceiling is the floor.
        //
        // Doubled step by step and saturated at max_delay: both delays are
        // configurable (settings.json provider_retry), so base << attempt can
        // overflow where the constants it replaced could not.
        auto ceiling = std::min(base_delay_, max_delay_);
        for (int i = 0; i < attempt && ceiling < max_delay_; ++i) {
            ceiling = ceiling > max_delay_ / 2 ? max_delay_ : ceiling * 2;
        }
        const std::int64_t half = ceiling.count() / 2;
        std::uniform_int_distribution<std::int64_t> pick(0, ceiling.count() - half);
        delay = std::chrono::milliseconds{half + pick(jitter_)};
    }

    // The server's own hint outranks the computed backoff: retrying a 429
    // sooner than its Retry-After converts one rate-limit event into
    // max_retries more.
    if (retry_after && *retry_after > delay) delay = *retry_after;
    return delay;
}

bool RetryPolicy::Wait(std::chrono::milliseconds delay) {
    // Slept in slices, polling cancellation. Sleeping the whole delay would
    // make CancelTurn wait out a backoff the user just asked to abandon --
    // the same argument that put a cancel-polling sink in the compactor.
    for (std::chrono::milliseconds slept{0}; slept < delay; slept += common::kCancelPollSlice) {
        if (Cancelled()) return false;
        std::this_thread::sleep_for(std::min(common::kCancelPollSlice, delay - slept));
    }
    return !Cancelled();
}

// A provider's "this request does not fit the model's window" refusal. There
// is no portable error code -- Anthropic, OpenAI and the local servers each
// phrase it differently -- so this is a message heuristic over a non-retryable
// 400/413. A false positive costs one compaction attempt; a false negative is
// the old behaviour (the turn fails).
bool RetryPolicy::IsContextOverflow(const llm::LlmError& error) {
    if (error.category() != llm::LlmErrorCategory::RequestError) return false;
    if (error.http_status() && *error.http_status() != common::kHttpBadRequest &&
        *error.http_status() != common::kHttpContentTooLarge) {
        return false;
    }
    std::string message = error.what();
    std::transform(message.begin(), message.end(), message.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* needle :
         {"context length", "context_length", "context window", "maximum context",
          "prompt is too long", "input is too long", "too many tokens", "exceeds the limit",
          "reduce the length", "request too large", "tokens exceed",
         // llama-server: "the request exceeds the available context size"
         "context size"}) {
        if (message.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace minimal::agent

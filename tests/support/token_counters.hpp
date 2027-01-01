#pragma once

// A token-counter registry holding the tokens-estimate plugin's "estimate"
// counter at its default ratio (4 bytes a token): what a session counts with
// out of the box, for tests that build a loop without loading plugins.

#include <memory>

#include "minimal/llm/token_counter.hpp"

#include "estimate_counter.hpp"

namespace minimal::testing {

inline const llm::TokenCounterRegistry& EstimateTokenCounters() {
    static const llm::TokenCounterRegistry registry = [] {
        llm::TokenCounterRegistry out;
        out.Register("estimate", std::make_shared<tokens_estimate::EstimateCounter>(
                                     tokens_estimate::EstimateConfig{}));
        return out;
    }();
    return registry;
}

}  // namespace minimal::testing

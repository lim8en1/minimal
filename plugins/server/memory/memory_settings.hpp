#pragma once

// ParseMemorySettings -- strict like every plugin config: a wrong type, an
// out-of-range value or an unknown field throws config::ConfigError naming it.

#include <nlohmann/json.hpp>

#include "policy.hpp"

namespace minimal::memory {

struct MemorySettings {
    // Estimated tokens all entries a session sees may spend in its context:
    // this project's and the global ones, facts and learned skills together.
    // A save that would exceed it fails.
    int budget_tokens = kDefaultBudgetTokens;
    int max_body_bytes = kDefaultMaxBodyBytes;
    // memory_save and memory_forget are FileWrite by default, so they follow
    // the operator's write-permission policy: a saved entry outlives the
    // session and, at global scope, follows the user into every project.
    // false makes them prompt-free.
    bool writes_prompt = true;
};

MemorySettings ParseMemorySettings(const nlohmann::json& config);

}  // namespace minimal::memory

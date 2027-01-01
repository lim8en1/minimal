#pragma once

// Facts of the Anthropic API that more than one part of this plugin relies
// on (judgment calls live in policy.hpp).

namespace minimal::provider_anthropic {

// The Messages API version every request names (anthropic-version).
inline constexpr const char* kAnthropicVersion = "2023-06-01";

// NOLINTBEGIN(readability-magic-numbers) -- documented API limits.
// The smallest thinking budget the API accepts (budget_tokens).
inline constexpr int kMinThinkingBudgetTokens = 1024;
// GET /v1/models' largest page (limit).
inline constexpr int kModelsPageLimit = 1000;
// The sampling values a request with thinking on may carry (this API
// version): temperature only 1, top_p from 0.95 to 1, no top_k.
inline constexpr double kThinkingTemperature = 1.0;
inline constexpr double kThinkingMinTopP = 0.95;
inline constexpr double kThinkingMaxTopP = 1.0;
// NOLINTEND(readability-magic-numbers)

}  // namespace minimal::provider_anthropic

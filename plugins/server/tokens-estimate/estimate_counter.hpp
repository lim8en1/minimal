#pragma once

// The "estimate" token counter: serialized bytes over a bytes-per-token
// ratio. Additive -- any span counts, and the counts sum -- so core asks it
// per message and caches. A heuristic, never a measurement: the status bar
// marks its figures "~", and core anchors them to what the backend reports.

#include <cstdint>
#include <optional>
#include <span>

#include <nlohmann/json.hpp>

#include "minimal/llm/message.hpp"
#include "minimal/llm/token_counter.hpp"

#include "policy.hpp"

namespace minimal::tokens_estimate {

struct EstimateConfig {
    std::int64_t bytes_per_token = kDefaultBytesPerToken;
};

// plugins.d/tokens-estimate.json. Throws config::ConfigError on a bad value.
EstimateConfig ParseEstimateConfig(const nlohmann::json& config);

// The serialized size of the content, without serializing it: text as is,
// tool inputs and schemas sized the way dump() would print them. A stable
// approximation, not byte equality with a string nobody keeps.
std::int64_t EstimateBytes(const std::optional<std::string>& system,
                           std::span<const llm::ToolDefinition> tools,
                           std::span<const llm::Message> messages);
std::int64_t JsonSizeEstimate(const nlohmann::json& value);

class EstimateCounter final : public llm::TokenCounter {
public:
    explicit EstimateCounter(EstimateConfig config) : config_(config) {}

    llm::CountBasis Basis() const override { return llm::CountBasis::Additive; }
    std::optional<std::int64_t> Count(const llm::TokenCountInput& input) const override;

private:
    EstimateConfig config_;
};

}  // namespace minimal::tokens_estimate

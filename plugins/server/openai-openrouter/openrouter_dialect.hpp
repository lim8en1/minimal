#pragma once

// OpenRouter behind provider-openai: what its chat-completions endpoint reads
// and reports beyond the plain protocol.
//
//   options.app_id      true: app-attribution headers on every request, chat
//                       and discovery alike (AppendAppAttribution).
//   session_id          the harness session id as a top-level body field, by
//                       default: OpenRouter's provider-sticky-routing key, so
//                       a session lands on the endpoint whose prompt cache is
//                       warm (SessionIdRoutingValue).
//   cache markers       parameters.cache_control: true puts Anthropic-style
//                       breakpoints on the system prompt and the conversation
//                       tail -- how Anthropic-model caching is reached through
//                       OpenRouter -- with parameters.cache_ttl ("5m"/"1h").
//   reasoning           `reasoning_details` (encrypted or signed reasoning, per
//                       upstream) beside the text, and both sent back to the
//                       model that wrote them as `reasoning` and
//                       `reasoning_details`. Without details the host reads
//                       the text as on any entry.
//   errors              error.metadata.provider_name / .raw name the upstream
//                       that failed (its numeric error.code, the status, is
//                       read by the host on every entry).
//   catalog             context_length, top_provider.max_completion_tokens,
//                       and the effort ladder: reasoning.supported_efforts
//                       (EffortLadder; a reasoning object without it is a
//                       toggle, no ladder).

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_openrouter {

inline constexpr std::string_view kDialectName = "openrouter";

// The effective top-level `session_id` body value for the request ("" =
// omit). The value rides llm::ChatRequest::session_id (set by the agent loop
// from the harness session id, compaction summarizer included). A boolean
// `parameters` "session_id" is CONSUMED (true keeps the dynamic value, false
// opts out); a STRING value is a static routing key that passes through the
// parameters verbatim and suppresses the dynamic one, so the wire never
// carries duplicate keys.
std::string SessionIdRoutingValue(const llm::ChatRequest& request);

// OpenRouter's reasoning_details pieces of one thinking stretch -- each a
// delta's array of detail objects -- as one array: consecutive entries of the
// same type and index are one detail streamed in parts, so their text and
// summary concatenate and any other field takes its latest value. An empty
// result is nothing (nullopt).
std::optional<std::string> MergeReasoningDetails(const std::vector<nlohmann::json>& pieces);

class OpenRouterDialect final : public ext::provider_openai::Dialect {
public:
    std::vector<std::string> OptionKeys() const override;
    void ValidateOptions(const nlohmann::json& options) const override;

    void ExtraHeaders(const llm::ProviderConfig& config,
                      std::vector<std::pair<std::string, std::string>>& headers) const override;
    bool ConsumesParameter(std::string_view key, const nlohmann::json& value) const override;
    nlohmann::json ExtraBodyFields(const llm::ChatRequest& request) const override;
    ext::provider_openai::CacheMarkers CacheMarking(const llm::ChatRequest& request) const override;

    std::optional<ext::provider_openai::ReasoningPiece> ReadReasoning(
        const nlohmann::json& message_or_delta) const override;
    std::optional<std::string> FoldReasoningData(
        const std::vector<nlohmann::json>& pieces) const override;
    ext::provider_openai::ReasoningReplay ReasoningOut(
        const std::vector<const llm::ThinkingBlock*>& blocks) const override;

    void EnrichError(const nlohmann::json& error,
                     ext::provider_openai::ErrorFacts& facts) const override;

    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override;
    std::optional<int> OutputCap(const nlohmann::json& row) const override;
    std::optional<std::vector<std::string>> EffortLadder(
        const nlohmann::json& metadata) const override;
};

}  // namespace minimal::openai_openrouter

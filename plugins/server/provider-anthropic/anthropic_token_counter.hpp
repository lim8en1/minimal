#pragma once

// The "anthropic" token counter: the Messages API's own count,
// POST <base>/v1/messages/count_tokens. Whole-request (ARCHITECTURE.md,
// "Token accounting"): the body is the chat request's, built by the same
// serializer, so what is counted is what would be sent. Free, with its own
// rate limit; Anthropic calls the figure an estimate, and core anchors it to
// the reported usage all the same. The body is BuildRequestBody's, for a
// count (BodyFor::kCountTokens).

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "minimal/llm/token_counter.hpp"
#include "minimal/net/http_client.hpp"

namespace minimal::provider_anthropic {

// Pure: `input_tokens` of a count_tokens response. Throws std::runtime_error
// on a body that does not carry a non-negative integer there.
std::int64_t ParseCountTokensResponse(const std::string& body);

// Stateless, like the provider: one instance counts for every session.
class AnthropicTokenCounter : public llm::TokenCounter {
public:
    explicit AnthropicTokenCounter(const net::HttpClient& http) : http_(http) {}

    llm::CountBasis Basis() const override { return llm::CountBasis::WholeRequest; }
    // nullopt for another backend's model, a request with no message (the
    // endpoint counts only a valid request), or a session already cancelled.
    // A refusal or a transport failure throws: core counts it a failure and
    // moves on.
    std::optional<std::int64_t> Count(const llm::TokenCountInput& input) const override;
    std::optional<std::string> CheckModel(std::string_view backend,
                                          const llm::ProviderConfig& connection) const override;

private:
    net::HttpClient http_;
};

}  // namespace minimal::provider_anthropic

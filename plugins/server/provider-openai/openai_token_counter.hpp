#pragma once

// The "openai" token counter: the entry's dialect counts (Dialect::
// CountTokens) the chat body this plugin would send, by whatever its platform
// offers -- llama-server's template and tokenizer, for one. The plain
// protocol has no count: an entry whose dialect does not count answers
// "cannot count", and core moves on to the next counter. Whole-request: a
// count is a call.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "minimal/llm/token_counter.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::provider_openai {

// Stateless: one instance counts for every session. `services` resolves the
// entry's dialect when it counts -- a dialect plugin may load after this one.
class OpenAiTokenCounter : public llm::TokenCounter {
public:
    OpenAiTokenCounter(const net::HttpClient& http, const plugins::ServiceRegistry* services)
        : http_(http), services_(services) {}

    llm::CountBasis Basis() const override { return llm::CountBasis::WholeRequest; }
    std::optional<std::int64_t> Count(const llm::TokenCountInput& input) const override;
    std::optional<std::string> CheckModel(std::string_view backend,
                                          const llm::ProviderConfig& connection) const override;

private:
    net::HttpClient http_;
    const plugins::ServiceRegistry* services_;
};

}  // namespace minimal::provider_openai

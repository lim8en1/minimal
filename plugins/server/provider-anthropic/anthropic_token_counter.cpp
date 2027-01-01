#include "anthropic_token_counter.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/http_status.hpp"
#include "minimal/llm/provider.hpp"

#include "anthropic_error_mapping.hpp"
#include "anthropic_request.hpp"
#include "api_limits.hpp"
#include "policy.hpp"

namespace minimal::provider_anthropic {

namespace {

// The backend kind this plugin's provider factory registers.
constexpr std::string_view kBackend = "anthropic";

// The Messages API fields count_tokens takes; the rest of a chat body
// (max_tokens, stream, sampling, the top-level cache_control) it refuses or
// ignores.
constexpr std::array<std::string_view, 6> kCountedFields = {
    "model", "system", "tools", "tool_choice", "thinking", "messages",
};

}  // namespace

std::string BuildCountTokensBody(const llm::ChatRequest& request) {
    llm::ChatRequest chat = request;
    // The chat serializer demands an output cap; count_tokens takes none.
    if (!chat.max_tokens) chat.max_tokens = 1;
    nlohmann::json body = nlohmann::json::parse(BuildRequestBody(chat, /*stream=*/false));
    nlohmann::json out = nlohmann::json::object();
    for (const std::string_view field : kCountedFields) {
        const std::string key(field);
        if (const auto it = body.find(key); it != body.end()) out[key] = std::move(*it);
    }
    return out.dump();
}

std::int64_t ParseCountTokensResponse(const std::string& body) {
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(body);
    } catch (const nlohmann::json::exception&) {
        throw std::runtime_error("count_tokens: response is not valid JSON");
    }
    const auto it = doc.is_object() ? doc.find("input_tokens") : doc.end();
    if (it == doc.end() || !it->is_number_integer() || it->get<std::int64_t>() < 0) {
        throw std::runtime_error("count_tokens: response carries no input_tokens count");
    }
    return it->get<std::int64_t>();
}

std::optional<std::int64_t> AnthropicTokenCounter::Count(const llm::TokenCountInput& input) const {
    if (input.backend != kBackend || input.messages.empty()) return std::nullopt;
    const llm::ProviderConfig& config = input.connection;

    llm::ChatRequest chat;
    chat.system = input.system;
    chat.tools.assign(input.tools.begin(), input.tools.end());
    chat.messages = input.messages;
    chat.model = config.model_name;

    net::HttpRequest request;
    std::string base = config.base_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    request.url = base + "/v1/messages/count_tokens";
    request.headers.push_back({"Content-Type", "application/json"});
    request.headers.push_back({"anthropic-version", kAnthropicVersion});
    if (const auto key = llm::RequestApiKey(config)) {
        request.headers.push_back({"x-api-key", *key});
    }
    for (const auto& [name, value] : config.headers) {
        request.headers.push_back({name, value});
    }
    request.body = BuildCountTokensBody(chat);
    // Core stops waiting at the deadline: the transfer stops there too, so a
    // slow count does not hold a connection past its use.
    const auto left = std::max(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   input.deadline - std::chrono::steady_clock::now()),
                               std::chrono::milliseconds(1));
    request.connect_timeout = std::min(config.connect_timeout, left);
    request.request_timeout = left;
    request.should_abort = input.should_abort;
    request.max_response_bytes = kMaxCountTokensResponseBytes;

    const net::HttpResponse response = http_.Post(request);
    if (!common::IsSuccessStatus(response.status)) {
        throw ClassifyHttpFailure(response.status, response.body, response.headers);
    }
    return ParseCountTokensResponse(response.body);
}

std::optional<std::string> AnthropicTokenCounter::CheckModel(
    std::string_view backend, const llm::ProviderConfig& connection) const {
    (void)connection;
    if (backend == kBackend) return std::nullopt;
    return "it counts only through the Anthropic Messages API (backend \"anthropic\"), not "
           "backend \"" + std::string(backend) + "\"";
}

}  // namespace minimal::provider_anthropic

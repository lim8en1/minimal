#include "openai_token_counter.hpp"

#include <algorithm>
#include <chrono>

#include "minimal/common/http_status.hpp"
#include "minimal/llm/chat.hpp"
#include "minimal/llm/provider.hpp"

#include "openai_dialects.hpp"
#include "openai_error_mapping.hpp"
#include "openai_options.hpp"
#include "openai_request.hpp"

namespace minimal::provider_openai {

namespace {

// The backend kind this plugin's provider factory registers.
constexpr std::string_view kBackend = "openai";

}  // namespace

std::optional<std::int64_t> OpenAiTokenCounter::Count(const llm::TokenCountInput& input) const {
    if (input.backend != kBackend || input.messages.empty()) return std::nullopt;
    const llm::ProviderConfig& config = input.connection;
    const Dialect* dialect = FindDialect(services_, config.dialect);
    if (dialect == nullptr || !dialect->CountsTokens()) return std::nullopt;
    if (input.should_abort && input.should_abort()) return std::nullopt;

    llm::ChatRequest chat;
    chat.system = input.system;
    chat.tools.assign(input.tools.begin(), input.tools.end());
    chat.messages = input.messages;
    chat.model = config.model_name;
    chat.parameters = input.parameters;
    const std::string body = BuildRequestBody(chat, /*stream=*/false, MaxTokensField(config),
                                              *dialect, ReplaysReasoning(config));

    const ext::provider_openai::CountPost post = [&](const std::string& url, const std::string& payload) {
        net::HttpRequest request;
        request.url = url;
        request.headers.push_back({"Content-Type", "application/json"});
        if (const auto key = llm::RequestApiKey(config)) {
            request.headers.push_back({"Authorization", "Bearer " + *key});
        }
        for (auto& [name, value] : EntryHeaders(config, *dialect)) {
            request.headers.push_back({std::move(name), std::move(value)});
        }
        request.body = payload;
        // Core stops waiting at the deadline: the transfer stops there too.
        const auto left = std::max(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       input.deadline - std::chrono::steady_clock::now()),
                                   std::chrono::milliseconds(1));
        request.connect_timeout = std::min(config.connect_timeout, left);
        request.request_timeout = left;
        request.should_abort = input.should_abort;
        net::HttpResponse response = http_.Post(request);
        if (!common::IsSuccessStatus(response.status)) {
            throw ClassifyHttpFailure(response.status, response.body, response.headers, *dialect);
        }
        return std::move(response.body);
    };
    return dialect->CountTokens(config, body, post);
}

std::optional<std::string> OpenAiTokenCounter::CheckModel(
    std::string_view backend, const llm::ProviderConfig& connection) const {
    if (backend != kBackend) {
        return "it counts only through provider-openai (backend \"openai\"), not backend \"" +
               std::string(backend) + "\"";
    }
    // A dialect plugin that is missing is the entry's own error, reported
    // beside it.
    const Dialect* dialect = FindDialect(services_, connection.dialect);
    if (dialect == nullptr || dialect->CountsTokens()) return std::nullopt;
    return connection.dialect.empty()
               ? std::string("the plain OpenAI protocol has no token count; the next counter "
                             "counts instead")
               : "dialect '" + connection.dialect +
                     "' has no token count; the next counter counts instead";
}

}  // namespace minimal::provider_openai

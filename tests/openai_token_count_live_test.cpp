// Live token-count check. Opt-in, because it needs a running llama.cpp
// llama-server: set MINIMAL_LLM_BASE_URL (e.g. http://localhost:8080/v1) and
// MINIMAL_LLM_MODEL. Each request built by the REAL request builder is
// counted by the "openai" counter through openai-llamacpp's dialect, then
// sent, and the count must match the prompt_tokens the server reports for
// it. Either unset (the default, and CI), it skips. The offline
// openai_token_counter tests pin the same calls against a fake server.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai-llamacpp/llamacpp_dialect.hpp"
#include "openai_request.hpp"
#include "openai_token_counter.hpp"

using namespace minimal;

TEST_CASE("the llamacpp count is what a live llama-server reports",
          "[openai_token_counter][live]") {
    const char* base_url = std::getenv("MINIMAL_LLM_BASE_URL");
    const char* model = std::getenv("MINIMAL_LLM_MODEL");
    if (base_url == nullptr || std::string(base_url).empty() || model == nullptr ||
        std::string(model).empty()) {
        SKIP("MINIMAL_LLM_BASE_URL and MINIMAL_LLM_MODEL not set -- no live backend");
    }
    openai_llamacpp::LlamaCppDialect dialect;
    plugins::ServiceRegistry services;
    services.Provide(ext::provider_openai::DialectServiceName("llamacpp"), &dialect);
    services.Seal();
    llm::ProviderConfig connection;
    connection.base_url = base_url;
    connection.model_name = model;
    connection.dialect = "llamacpp";
    const provider_openai::OpenAiTokenCounter counter{net::HttpClient{}, &services};
    const nlohmann::json parameters = nlohmann::json::object();

    const std::optional<std::string> system = std::string("You are terse. Answer in one word.");
    const std::vector<llm::ToolDefinition> tools{llm::ToolDefinition{
        "read_file", "Reads a file and returns its text.",
        nlohmann::json::parse(R"({"type":"object","properties":{"path":{"type":"string"}},
                                  "required":["path"]})")}};
    const std::vector<std::vector<llm::Message>> conversations{
        {llm::Message{llm::Role::User, {llm::TextBlock{"Say hi."}}}},
        {llm::Message{llm::Role::User, {llm::TextBlock{"What is 2+2?"}}},
         llm::Message{llm::Role::Assistant, {llm::TextBlock{"4"}}},
         llm::Message{llm::Role::User, {llm::TextBlock{std::string(2000, 'z')}}}},
    };
    for (const bool with_tools : {false, true}) {
        for (const auto& messages : conversations) {
            const std::span<const llm::ToolDefinition> offered =
                with_tools ? std::span<const llm::ToolDefinition>(tools)
                           : std::span<const llm::ToolDefinition>();
            const auto counted = counter.Count(llm::TokenCountInput{
                "openai", connection, parameters, system, offered, messages, {},
                // A router loads the model on first use.
                std::chrono::steady_clock::now() + std::chrono::minutes(5)});
            REQUIRE(counted);

            llm::ChatRequest request;
            request.system = system;
            request.tools.assign(offered.begin(), offered.end());
            request.messages = messages;
            request.model = model;
            request.max_tokens = 1;
            net::HttpRequest http;
            std::string url = base_url;
            while (!url.empty() && url.back() == '/') url.pop_back();
            http.url = url + "/chat/completions";
            http.headers.push_back({"Content-Type", "application/json"});
            http.request_timeout = std::chrono::minutes(5);
            http.body = provider_openai::BuildRequestBody(request, /*stream=*/false, "max_tokens",
                                                          dialect);
            const net::HttpResponse response = net::HttpClient{}.Post(http);
            INFO("HTTP " << response.status << ": " << response.body.substr(0, 300));
            REQUIRE(response.status == 200);
            const auto reported = nlohmann::json::parse(response.body)
                                      .at("usage")
                                      .at("prompt_tokens")
                                      .get<std::int64_t>();
            UNSCOPED_INFO("tools " << with_tools << ", " << messages.size()
                                   << " messages: counted " << *counted << ", reported "
                                   << reported);
            CHECK(*counted == reported);
        }
    }
}

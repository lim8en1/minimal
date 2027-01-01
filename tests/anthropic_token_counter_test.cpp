// provider-anthropic's "anthropic" token counter: the count_tokens body, the
// response, and a count through a loopback server.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "anthropic_request.hpp"
#include "anthropic_token_counter.hpp"
#include "loopback_http_server.hpp"
#include "minimal/llm/provider.hpp"

using namespace minimal;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;
using minimal::test::SilentHttpServer;

namespace {

struct Count {
    llm::ProviderConfig connection;
    std::optional<std::string> system = std::string("be brief");
    std::vector<llm::ToolDefinition> tools{
        llm::ToolDefinition{"read", "reads a file", nlohmann::json{{"type", "object"}}}};
    std::vector<llm::Message> messages{llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    nlohmann::json parameters = nlohmann::json::object();
    std::string backend = "anthropic";
    std::chrono::milliseconds budget{2000};
    std::function<bool()> should_abort;

    explicit Count(std::string base_url) {
        connection.base_url = std::move(base_url);
        connection.model_name = "claude-test";
    }

    std::optional<std::int64_t> Run() const {
        const provider_anthropic::AnthropicTokenCounter counter{net::HttpClient{}};
        return counter.Count(llm::TokenCountInput{
            backend, connection, parameters, system, tools, messages, should_abort,
            std::chrono::steady_clock::now() + budget});
    }
};

}  // namespace

TEST_CASE("the count_tokens body is the chat body's counted fields",
          "[anthropic_token_counter][anthropic_request][tokens]") {
    const std::vector<llm::Message> messages{
        llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    llm::ChatRequest request;
    request.model = "claude-test";
    request.system = "be brief";
    request.tools = {llm::ToolDefinition{"read", "reads a file", nlohmann::json{{"type", "object"}}}};
    request.messages = messages;
    request.parameters = {{"temperature", 0.5},
                          {"thinking", {{"type", "enabled"}, {"budget_tokens", 4096}}}};

    // No max_tokens: a count needs none.
    const auto body = nlohmann::json::parse(provider_anthropic::BuildRequestBody(
        request, /*stream=*/false, provider_anthropic::BodyFor::kCountTokens));

    CHECK(body.at("model") == "claude-test");
    CHECK(body.at("messages").size() == 1);
    CHECK(body.at("tools").at(0).at("name") == "read");
    CHECK(body.contains("system"));
    // Thinking is rendered into the count, as given.
    CHECK(body.at("thinking").at("budget_tokens") == 4096);
    // Chat's own: an output cap the chat serializer demands, the stream
    // flag, sampling and the request-level cache breakpoint.
    for (const char* field : {"max_tokens", "stream", "temperature", "cache_control"}) {
        INFO(field);
        CHECK_FALSE(body.contains(field));
    }
}

TEST_CASE("a count_tokens response is its input_tokens", "[anthropic_token_counter][tokens]") {
    CHECK(provider_anthropic::ParseCountTokensResponse(R"({"input_tokens": 42})") == 42);
    CHECK(provider_anthropic::ParseCountTokensResponse(R"({"input_tokens": 0})") == 0);
    std::string deep(600, '[');
    deep.append(600, ']');
    CHECK_THROWS_AS(provider_anthropic::ParseCountTokensResponse(deep), std::runtime_error);
    for (const char* body : {"not json", "[]", "{}", R"({"input_tokens": -1})",
                             R"({"input_tokens": "42"})", R"({"input_tokens": 4.5})"}) {
        INFO(body);
        CHECK_THROWS_AS(provider_anthropic::ParseCountTokensResponse(body), std::runtime_error);
    }
}

TEST_CASE("the anthropic counter asks count_tokens, with the chat path's headers",
          "[anthropic_token_counter][tokens]") {
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"input_tokens": 1234})")});
    Count count(server.url("/"));
    count.connection.headers = {{"X-Tenant", "t1"}};

    CHECK(count.Run() == 1234);

    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].rfind("POST /v1/messages/count_tokens ", 0) == 0);
    CHECK(requests[0].find("anthropic-version: 2023-06-01") != std::string::npos);
    CHECK(requests[0].find("X-Tenant: t1") != std::string::npos);
}

TEST_CASE("the anthropic counter counts only what it can", "[anthropic_token_counter][tokens]") {
    // No server: neither case makes a call.
    Count count("http://127.0.0.1:9");
    SECTION("another backend's model") {
        count.backend = "openai";
        CHECK_FALSE(count.Run());
    }
    SECTION("a request with no message -- not a valid one to count") {
        count.messages.clear();
        CHECK_FALSE(count.Run());
    }
    SECTION("a session already cancelled") {
        count.should_abort = [] { return true; };
        CHECK_FALSE(count.Run());
    }
}

TEST_CASE("the anthropic counter throws on a refusal and past its deadline",
          "[anthropic_token_counter][tokens]") {
    SECTION("a refusal is the provider's classified error") {
        LoopbackHttpServer server({HttpResponseOf(
            429, "Too Many Requests", "application/json",
            R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})")});
        CHECK_THROWS_AS(Count(server.url("/")).Run(), llm::LlmError);
    }
    SECTION("a server that never answers is left at the deadline") {
        SilentHttpServer server;
        Count count(server.url("/"));
        count.budget = std::chrono::milliseconds(50);
        CHECK_THROWS(count.Run());
    }
}

TEST_CASE("the anthropic counter says it serves only an anthropic backend",
          "[anthropic_token_counter][tokens]") {
    const provider_anthropic::AnthropicTokenCounter counter{net::HttpClient{}};
    const llm::ProviderConfig connection;
    CHECK_FALSE(counter.CheckModel("anthropic", connection));
    const auto problem = counter.CheckModel("openai", connection);
    REQUIRE(problem);
    CHECK(problem->find("\"openai\"") != std::string::npos);
}

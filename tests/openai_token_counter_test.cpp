// provider-openai's "openai" token counter and openai-llamacpp's count
// (Dialect::CountTokens): the dialect through a recording post, the counter
// through a loopback server.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "loopback_http_server.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai-llamacpp/llamacpp_dialect.hpp"
#include "openai_token_counter.hpp"

using namespace minimal;
using minimal::openai_llamacpp::LlamaCppDialect;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

// A post that records what it was asked and answers from a script.
struct RecordingPost {
    std::vector<std::pair<std::string, std::string>> asked;
    std::vector<std::string> replies;

    ext::provider_openai::CountPost Bind() {
        return [this](const std::string& url, const std::string& body) {
            asked.emplace_back(url, body);
            REQUIRE(asked.size() <= replies.size());
            return replies[asked.size() - 1];
        };
    }
};

llm::ProviderConfig Connection(std::string base_url, std::string dialect = "llamacpp") {
    llm::ProviderConfig config;
    config.base_url = std::move(base_url);
    config.model_name = "qwen";
    config.dialect = std::move(dialect);
    return config;
}

// A dialect with every hook at its default: no count.
class PlainDialect final : public ext::provider_openai::Dialect {};

struct Count {
    LlamaCppDialect dialect;
    PlainDialect plain;
    plugins::ServiceRegistry services;
    llm::ProviderConfig connection;
    std::optional<std::string> system = std::string("be brief");
    std::vector<llm::ToolDefinition> tools;
    std::vector<llm::Message> messages{llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    nlohmann::json parameters = nlohmann::json::object();
    std::function<bool()> should_abort;
    std::string backend = "openai";

    explicit Count(llm::ProviderConfig config) : connection(std::move(config)) {
        services.Provide(ext::provider_openai::DialectServiceName("llamacpp"), &dialect);
        services.Provide(ext::provider_openai::DialectServiceName("plain"), &plain);
        services.Seal();
    }

    provider_openai::OpenAiTokenCounter Counter() const {
        return provider_openai::OpenAiTokenCounter{net::HttpClient{}, &services};
    }

    std::optional<std::int64_t> Run() const {
        const provider_openai::OpenAiTokenCounter counter{net::HttpClient{}, &services};
        return counter.Count(llm::TokenCountInput{
            backend, connection, parameters, system, tools, messages, should_abort,
            std::chrono::steady_clock::now() + std::chrono::seconds(2)});
    }
};

}  // namespace

TEST_CASE("llama.cpp counts the rendered template's tokens", "[openai_llamacpp][tokens]") {
    const LlamaCppDialect dialect;
    RecordingPost post;
    post.replies = {R"({"prompt": "<|im_start|>user\nhi<|im_end|>\n"})",
                    R"({"tokens": [1, 2, 3, 4, 5]})"};
    const std::string chat_body = R"({"model":"qwen","messages":[{"role":"user","content":"hi"}]})";

    SECTION("at the server's root, beside /v1") {
        CHECK(dialect.CountTokens(Connection("http://h:1/v1/"), chat_body, post.Bind()) == 5);
    }
    SECTION("a base without /v1 is the root") {
        CHECK(dialect.CountTokens(Connection("http://h:1"), chat_body, post.Bind()) == 5);
    }
    REQUIRE(post.asked.size() == 2);
    CHECK(post.asked[0].first == "http://h:1/apply-template");
    // The chat body as sent: the template renders what the chat would.
    CHECK(post.asked[0].second == chat_body);
    CHECK(post.asked[1].first == "http://h:1/tokenize");
    const auto tokenize = nlohmann::json::parse(post.asked[1].second);
    CHECK(tokenize.at("content") == "<|im_start|>user\nhi<|im_end|>\n");
    // As the server tokenizes a chat prompt: the template's special tokens
    // parsed, the model's own BOS added.
    CHECK(tokenize.at("add_special") == true);
    CHECK(tokenize.at("parse_special") == true);
    // A router picks the model by the body's.
    CHECK(tokenize.at("model") == "qwen");
}

TEST_CASE("llama.cpp's root is a path's /v1 off, never the host's", "[openai_llamacpp][tokens]") {
    const LlamaCppDialect dialect;
    RecordingPost post;
    post.replies = {R"({"prompt": "p"})", R"({"tokens": [1]})"};
    CHECK(dialect.CountTokens(Connection("http://v1"), "{}", post.Bind()) == 1);
    REQUIRE(post.asked.size() == 2);
    CHECK(post.asked[0].first == "http://v1/apply-template");
}

TEST_CASE("llama.cpp's count throws on a reply it cannot read", "[openai_llamacpp][tokens]") {
    const LlamaCppDialect dialect;
    const auto count = [&dialect](std::vector<std::string> replies) {
        RecordingPost post;
        post.replies = std::move(replies);
        return dialect.CountTokens(Connection("http://h:1/v1"), "{}", post.Bind());
    };
    CHECK_THROWS_AS(count({"not json"}), std::runtime_error);
    CHECK_THROWS_AS(count({R"({"prompt": 7})"}), std::runtime_error);
    CHECK_THROWS_AS(count({R"({"prompt": "p"})", R"({"tokens": "1 2"})"}), std::runtime_error);
    CHECK_THROWS_AS(count({R"({"prompt": "p"})", "[]"}), std::runtime_error);
}

TEST_CASE("the openai counter asks the entry's dialect, through the entry's connection",
          "[openai_token_counter][tokens]") {
    LoopbackHttpServer server({
        HttpResponseOf(200, "OK", "application/json", R"({"prompt": "rendered"})"),
        HttpResponseOf(200, "OK", "application/json", R"({"tokens": [9, 9, 9]})"),
    });
    Count count(Connection(server.url("/v1")));
    count.connection.headers = {{"X-Tenant", "t1"}};

    CHECK(count.Run() == 3);

    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].rfind("POST /apply-template ", 0) == 0);
    CHECK(requests[1].rfind("POST /tokenize ", 0) == 0);
    CHECK(requests[0].find("X-Tenant: t1") != std::string::npos);
}

TEST_CASE("the openai counter counts only where a dialect can", "[openai_token_counter][tokens]") {
    // No server: none of these makes a call.
    Count count(Connection("http://127.0.0.1:9/v1"));
    SECTION("another backend's model") { count.backend = "anthropic"; }
    SECTION("the plain protocol has no count") { count.connection.dialect = ""; }
    SECTION("a dialect no loaded plugin provides") { count.connection.dialect = "nope"; }
    SECTION("a dialect that does not count") { count.connection.dialect = "plain"; }
    SECTION("a session already cancelled") { count.should_abort = [] { return true; }; }
    SECTION("a request with no message") { count.messages.clear(); }
    CHECK_FALSE(count.Run());
}

TEST_CASE("the openai counter throws on a refusal", "[openai_token_counter][tokens]") {
    LoopbackHttpServer server({HttpResponseOf(
        503, "Service Unavailable", "application/json",
        R"({"error": {"code": 503, "message": "Loading model", "type": "unavailable_error"}})")});
    CHECK_THROWS_AS(Count(Connection(server.url("/v1"))).Run(), llm::LlmError);
}

TEST_CASE("the openai counter says where it cannot count", "[openai_token_counter][tokens]") {
    const Count count(Connection("http://h/v1"));
    const auto counter = count.Counter();
    CHECK_FALSE(counter.CheckModel("openai", Connection("http://h/v1")));
    // A missing dialect is the entry's own error, reported beside it.
    CHECK_FALSE(counter.CheckModel("openai", Connection("http://h/v1", "nope")));
    const auto other = counter.CheckModel("anthropic", Connection("http://h/v1"));
    REQUIRE(other);
    CHECK(other->find("\"anthropic\"") != std::string::npos);
    const auto plain = counter.CheckModel("openai", Connection("http://h/v1", ""));
    REQUIRE(plain);
    CHECK(plain->find("plain OpenAI protocol has no token count") != std::string::npos);
    const auto named = counter.CheckModel("openai", Connection("http://h/v1", "plain"));
    REQUIRE(named);
    CHECK(named->find("dialect 'plain' has no token count") != std::string::npos);
}

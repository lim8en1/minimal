// OpenAiProvider's glue, end to end against a loopback server: the parsers
// and classifiers are tested on their own (openai_*_test.cpp); these pin what
// only the glue decides -- a cancel's outcome, an in-band failure reaching
// the caller as the backend's classified error, and an over-nested tool call
// reaching it as a marked call rather than an error.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <stdexcept>
#include <utility>
#include <variant>
#include <string>
#include <vector>

#include "loopback_http_server.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/policy.hpp"
#include "openai_provider.hpp"

using namespace minimal;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

struct Request {
    std::vector<llm::Message> messages{llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    llm::ChatRequest request;

    Request() {
        request.model = "m";
        request.messages = messages;
    }
};

provider_openai::OpenAiProvider ProviderFor(const LoopbackHttpServer& server) {
    llm::ProviderConfig config;
    config.base_url = server.url("/v1");
    return provider_openai::OpenAiProvider(config);
}

}  // namespace

TEST_CASE("OpenAiProvider::Complete: a cancel is a Cancelled response, not a Transport error",
          "[openai_provider][invariant]") {
    // Classified Transport, a retry policy would back off and re-issue the
    // request the user had just stopped.
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", "{}")},
                              std::chrono::milliseconds(1500));
    Request fixture;
    fixture.request.should_abort = [] { return true; };
    const llm::ChatResponse response = ProviderFor(server).Complete(fixture.request);
    CHECK(response.stop_reason == llm::StopReason::Cancelled);
    CHECK(response.content.empty());
}

TEST_CASE("OpenAiProvider::Complete: a 200 carrying an error is the backend's error",
          "[openai_provider]") {
    LoopbackHttpServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"error":{"message":"Provider returned error","code":"server_error"}})")});
    Request fixture;
    try {
        ProviderFor(server).Complete(fixture.request);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::ServerError);
        CHECK(std::string(error.what()) == "Provider returned error");
    }
}

TEST_CASE("OpenAiProvider::StreamComplete: a mid-stream error chunk fails the turn, classified",
          "[openai_provider][invariant]") {
    // A gateway's shape. Ignored, the stream's [DONE] made the partial
    // answer a normal completion.
    const std::string body =
        "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"delta\":{\"content\":\"par\"},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"c1\",\"model\":\"m\",\"error\":{\"code\":\"rate_limit_exceeded\",\"message\":\"Rate limit exceeded\"},"
        "\"choices\":[{\"delta\":{\"content\":\"\"},\"finish_reason\":\"error\"}]}\n\n"
        "data: [DONE]\n\n";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
    Request fixture;
    std::vector<llm::StreamEvent> events;
    try {
        ProviderFor(server).StreamComplete(fixture.request, [&](const llm::StreamEvent& event) {
            events.push_back(event);
            return true;
        });
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::RateLimit);
        CHECK(error.is_retryable());
        CHECK(std::string(error.what()) == "Rate limit exceeded");
    }
}

namespace {

// Arguments one level past the depth limit: valid-looking JSON the parser
// must not recurse into.
std::string TooDeepArguments() { return std::string(llm::kMaxJsonDepth + 1, '['); }

const llm::ToolUseBlock& OnlyToolUse(const llm::ChatResponse& response) {
    REQUIRE(response.content.size() == 1);
    return std::get<llm::ToolUseBlock>(response.content.front());
}

}  // namespace

TEST_CASE("OpenAiProvider::Complete: arguments past the depth limit keep the call, marked",
          "[openai_provider][malformed_tool_call]") {
    // Thrown as a ParseError (non-retryable), one over-nested call failed the
    // whole turn; marked, the loop answers it and the turn goes on.
    nlohmann::json body = nlohmann::json::parse(
        R"({"id":"c1","model":"m","choices":[{"finish_reason":"tool_calls","message":{"role":"assistant",
            "tool_calls":[{"id":"call_1","type":"function","function":{"name":"read","arguments":""}}]}}]})");
    body["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] = TooDeepArguments();
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", body.dump())});
    Request fixture;
    const llm::ChatResponse response = ProviderFor(server).Complete(fixture.request);
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    const auto& use = OnlyToolUse(response);
    CHECK(use.id == "call_1");
    CHECK(use.input_too_deep);
    CHECK(use.malformed_input.has_value());
}

TEST_CASE("OpenAiProvider::StreamComplete: arguments past the depth limit keep the call, marked",
          "[openai_provider][malformed_tool_call]") {
    nlohmann::json chunk = nlohmann::json::parse(
        R"({"id":"c1","model":"m","choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_1","function":{"name":"read","arguments":""}}]},"finish_reason":null}]})");
    chunk["choices"][0]["delta"]["tool_calls"][0]["function"]["arguments"] = TooDeepArguments();
    const std::string body =
        "data: " + chunk.dump() + "\n\n" +
        "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
    Request fixture;
    const llm::ChatResponse response = ProviderFor(server).StreamComplete(
        fixture.request, [](const llm::StreamEvent&) { return true; });
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    const auto& use = OnlyToolUse(response);
    CHECK(use.id == "call_1");
    CHECK(use.input_too_deep);
    CHECK(use.malformed_input.has_value());
}

TEST_CASE("OpenAiProvider: a classified refusal from the body builder is kept as is",
          "[openai_provider]") {
    // Regression: the builder's guard re-wrapped an LlmError it threw itself,
    // prefixing its message.
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", "{}")});
    Request fixture;
    fixture.request.parameters = {{"n", 2}};
    try {
        ProviderFor(server).Complete(fixture.request);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::RequestError);
        CHECK(std::string(error.what()).rfind("parallel sampling", 0) == 0);
    }
}

namespace {

class ThrowingHeadersDialect final : public provider_openai::Dialect {
public:
    void ExtraHeaders(const llm::ProviderConfig&,
                      std::vector<std::pair<std::string, std::string>>&) const override {
        throw std::runtime_error("no headers");
    }
};

}  // namespace

TEST_CASE("OpenAiProvider: a dialect's header hook that throws is a classified request error",
          "[openai_provider]") {
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", "{}")});
    llm::ProviderConfig config;
    config.base_url = server.url("/v1");
    const ThrowingHeadersDialect dialect;
    provider_openai::OpenAiProvider provider(config, dialect);
    Request fixture;
    try {
        provider.Complete(fixture.request);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::RequestError);
    }
}

TEST_CASE("OpenAiProvider::StreamComplete: a finished stream without [DONE] still ends the message",
          "[openai_provider]") {
    // Regression: MessageStop came only from [DONE], so a stream the
    // provider accepted as whole never told the sink its message stopped.
    const std::string body =
        "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
    Request fixture;
    std::size_t stops = 0;
    const auto response = ProviderFor(server).StreamComplete(
        fixture.request, [&stops](const llm::StreamEvent& event) {
            if (std::holds_alternative<llm::MessageStopEvent>(event)) ++stops;
            return true;
        });
    CHECK(response.stop_reason == llm::StopReason::EndTurn);
    CHECK(stops == 1);
}

TEST_CASE("OpenAiProvider::StreamComplete: a sink refusing the owed MessageStop cancels the turn",
          "[openai_provider]") {
    // Regression: the refusal was dropped, and a cancel landing on the last
    // event came back as a completed turn, its calls to run.
    const std::string body =
        "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
    Request fixture;
    const auto response = ProviderFor(server).StreamComplete(
        fixture.request, [](const llm::StreamEvent& event) {
            return !std::holds_alternative<llm::MessageStopEvent>(event);
        });
    CHECK(response.stop_reason == llm::StopReason::Cancelled);
}

TEST_CASE("OpenAiProvider::StreamComplete: a sink refusing a stop on a cut stream cancels, "
          "never a retryable failure",
          "[openai_provider]") {
    // Regression: the refusal while closing a stream that ended without a
    // finish_reason was dropped, and the user's cancel became a Transport
    // error the retry policy would repeat.
    const std::string body =
        "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"delta\":{\"content\":\"par\"},\"finish_reason\":null}]}\n\n";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
    Request fixture;
    const auto response = ProviderFor(server).StreamComplete(
        fixture.request, [](const llm::StreamEvent& event) {
            return !std::holds_alternative<llm::ContentBlockStopEvent>(event);
        });
    CHECK(response.stop_reason == llm::StopReason::Cancelled);
}

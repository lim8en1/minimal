// AnthropicProvider's glue, end to end against a loopback server: the parsers
// and classifiers are tested on their own (anthropic_*_test.cpp); these pin
// what only the glue decides.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "anthropic_provider.hpp"
#include "anthropic_request.hpp"
#include "anthropic_thinking.hpp"
#include "log_capture.hpp"
#include "loopback_http_server.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/policy.hpp"

using namespace minimal;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

struct Request {
    std::vector<llm::Message> messages{llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    llm::ChatRequest request;

    Request() {
        request.model = "m";
        request.max_tokens = 1024;
        request.messages = messages;
    }
};

provider_anthropic::AnthropicProvider ProviderFor(const LoopbackHttpServer& server) {
    llm::ProviderConfig config;
    config.base_url = server.url("");
    return provider_anthropic::AnthropicProvider(config);
}

std::string Frame(const nlohmann::json& data) {
    return "event: " + data.at("type").get<std::string>() + "\ndata: " + data.dump() + "\n\n";
}

}  // namespace

TEST_CASE("AnthropicProvider::Complete: a cancel is a Cancelled response, not a Transport error",
          "[anthropic_provider][invariant]") {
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

TEST_CASE("AnthropicProvider::StreamComplete: input past the depth limit keeps the call, marked",
          "[anthropic_provider][malformed_tool_call]") {
    // Thrown as a ParseError (non-retryable), one over-nested call failed the
    // whole turn -- its text and its other calls with it; marked, the loop
    // answers it and the turn goes on.
    nlohmann::json delta = nlohmann::json::parse(
        R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":""}})");
    delta["delta"]["partial_json"] = std::string(llm::kMaxJsonDepth + 1, '[');
    const std::string body =
        Frame(nlohmann::json::parse(
            R"({"type":"message_start","message":{"id":"msg_1","model":"m","usage":{"input_tokens":1}}})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"writing it"}})")) +
        Frame(nlohmann::json::parse(R"({"type":"content_block_stop","index":0})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_1","name":"write","input":{}}})")) +
        Frame(delta) + Frame(nlohmann::json::parse(R"({"type":"content_block_stop","index":1})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":5}})")) +
        Frame(nlohmann::json::parse(R"({"type":"message_stop"})"));
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
    Request fixture;

    const llm::ChatResponse response = ProviderFor(server).StreamComplete(
        fixture.request, [](const llm::StreamEvent&) { return true; });

    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "writing it");
    const auto& use = std::get<llm::ToolUseBlock>(response.content[1]);
    CHECK(use.id == "toolu_1");
    CHECK(use.input == nlohmann::json::object());
    CHECK(use.input_too_deep);
    CHECK(use.malformed_input.has_value());
}

TEST_CASE("AnthropicProvider::Complete: input past the depth limit keeps the call, marked",
          "[anthropic_provider][malformed_tool_call]") {
    // The non-streaming wire carries the input as a JSON value, not a string:
    // the body's own depth guard used to refuse the whole response.
    const std::string body =
        R"({"id":"msg_1","model":"m","content":[{"type":"text","text":"writing it"},)"
        R"({"type":"tool_use","id":"toolu_1","name":"write","input":)" +
        std::string(llm::kMaxJsonDepth + 1, '[') + std::string(llm::kMaxJsonDepth + 1, ']') +
        R"(}],"stop_reason":"tool_use","usage":{"input_tokens":1,"output_tokens":5}})";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", body)});
    Request fixture;

    const llm::ChatResponse response = ProviderFor(server).Complete(fixture.request);

    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "writing it");
    const auto& use = std::get<llm::ToolUseBlock>(response.content[1]);
    CHECK(use.id == "toolu_1");
    CHECK(use.input == nlohmann::json::object());
    CHECK(use.input_too_deep);
    CHECK(use.malformed_input.has_value());
}

TEST_CASE("AnthropicProvider: thinking is stamped with the request's model",
          "[anthropic_provider]") {
    LoopbackHttpServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"id":"msg_1","type":"message","role":"assistant","model":"served",)"
        R"("content":[{"type":"thinking","thinking":"hm","signature":"s"},)"
        R"({"type":"text","text":"ok"}],"stop_reason":"end_turn",)"
        R"("usage":{"input_tokens":1,"output_tokens":1}})")});
    Request fixture;
    fixture.request.model = "claude-opus-5";
    const llm::ChatResponse response = ProviderFor(server).Complete(fixture.request);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(response.content[0]).producer == "claude-opus-5");
}

TEST_CASE("AnthropicProvider: signed and redacted thinking replay to their model only",
          "[anthropic_provider]") {
    // The whole round: the response's blocks as the provider hands them to
    // the loop (stamped, the record in provider_data), then the next request
    // to the same model and to another one.
    LoopbackHttpServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"id":"msg_1","type":"message","role":"assistant","model":"served",)"
        R"("content":[{"type":"thinking","thinking":"hm","signature":"s"},)"
        R"({"type":"redacted_thinking","data":"blob"},)"
        R"({"type":"text","text":"ok"}],"stop_reason":"end_turn",)"
        R"("usage":{"input_tokens":1,"output_tokens":1}})")});
    Request first;
    first.request.model = "claude-opus-5";
    const llm::ChatResponse response = ProviderFor(server).Complete(first.request);
    REQUIRE(response.content.size() == 3);

    const std::vector<llm::Message> history{
        llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}},
        llm::Message{llm::Role::Assistant, response.content},
        llm::Message{llm::Role::User, {llm::TextBlock{"more"}}}};
    const auto replayed = [&](const std::string& model) {
        llm::ChatRequest next;
        next.messages = history;
        next.model = model;
        next.max_tokens = 1024;
        return nlohmann::json::parse(provider_anthropic::BuildRequestBody(next, /*stream=*/false))
            ["messages"][1]["content"];
    };

    const nlohmann::json same = replayed("claude-opus-5");
    REQUIRE(same.size() == 3);
    CHECK(same[0] == nlohmann::json({{"type", "thinking"}, {"thinking", "hm"}, {"signature", "s"}}));
    CHECK(same[1] == nlohmann::json({{"type", "redacted_thinking"}, {"data", "blob"}}));
    CHECK(same[2]["type"] == "text");

    const nlohmann::json other = replayed("claude-sonnet-5");
    REQUIRE(other.size() == 1);
    CHECK(other[0]["type"] == "text");
}

TEST_CASE("AnthropicProvider: redacted thinking is stamped and keeps its data",
          "[anthropic_provider]") {
    const auto check_redacted = [](const llm::ChatResponse& response) {
        REQUIRE_FALSE(response.content.empty());
        REQUIRE(std::holds_alternative<llm::ThinkingBlock>(response.content[0]));
        const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
        CHECK(provider_anthropic::ReadThinkingRecord(thinking).data == std::optional<std::string>("blob"));
        CHECK(thinking.producer == "claude-opus-5");
    };
    SECTION("complete") {
        LoopbackHttpServer server({HttpResponseOf(
            200, "OK", "application/json",
            R"({"id":"msg_1","type":"message","role":"assistant","model":"served",)"
            R"("content":[{"type":"redacted_thinking","data":"blob"},)"
            R"({"type":"text","text":"ok"}],"stop_reason":"end_turn",)"
            R"("usage":{"input_tokens":1,"output_tokens":1}})")});
        Request fixture;
        fixture.request.model = "claude-opus-5";
        check_redacted(ProviderFor(server).Complete(fixture.request));
    }
    SECTION("streamed") {
        const auto frame = [](const char* json) { return Frame(nlohmann::json::parse(json)); };
        const std::string body =
            frame(R"({"type":"message_start","message":{"id":"msg_1","model":"served","usage":{"input_tokens":1}}})") +
            frame(R"({"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking","data":"blob"}})") +
            frame(R"({"type":"content_block_stop","index":0})") +
            frame(R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})") +
            frame(R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"ok"}})") +
            frame(R"({"type":"content_block_stop","index":1})") +
            frame(R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})") +
            frame(R"({"type":"message_stop"})");
        LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
        Request fixture;
        fixture.request.model = "claude-opus-5";
        check_redacted(ProviderFor(server).StreamComplete(
            fixture.request, [](const llm::StreamEvent&) { return true; }));
    }
}

TEST_CASE("AnthropicProvider::StreamComplete: thinking is stamped, its signature kept, "
          "on a finished and a cancelled stream",
          "[anthropic_provider]") {
    const auto frame = [](const char* json) { return Frame(nlohmann::json::parse(json)); };
    const std::string body =
        frame(R"({"type":"message_start","message":{"id":"msg_1","model":"served","usage":{"input_tokens":1}}})") +
        frame(R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})") +
        frame(R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"hm"}})") +
        frame(R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"s"}})") +
        frame(R"({"type":"content_block_stop","index":0})") +
        frame(R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})") +
        frame(R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"ok"}})") +
        frame(R"({"type":"content_block_stop","index":1})") +
        frame(R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})") +
        frame(R"({"type":"message_stop"})");
    const auto check_thinking = [](const llm::ChatResponse& response) {
        REQUIRE_FALSE(response.content.empty());
        const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
        CHECK(thinking.text == "hm");
        CHECK(provider_anthropic::ReadThinkingRecord(thinking).signature == std::optional<std::string>("s"));
        CHECK(thinking.producer == "claude-opus-5");
    };

    SECTION("finished") {
        LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
        Request fixture;
        fixture.request.model = "claude-opus-5";
        const auto response = ProviderFor(server).StreamComplete(
            fixture.request, [](const llm::StreamEvent&) { return true; });
        CHECK(response.stop_reason == llm::StopReason::EndTurn);
        check_thinking(response);
    }
    SECTION("cancelled by the sink at the text") {
        LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
        Request fixture;
        fixture.request.model = "claude-opus-5";
        const auto response = ProviderFor(server).StreamComplete(
            fixture.request, [](const llm::StreamEvent& event) {
                return !std::holds_alternative<llm::TextDeltaEvent>(event);
            });
        CHECK(response.stop_reason == llm::StopReason::Cancelled);
        check_thinking(response);
    }
}

TEST_CASE("AnthropicProvider::StreamComplete: a connection lost after message_stop keeps the answer",
          "[anthropic_provider][invariant]") {
    // Regression: the transfer error after a whole message was classified a
    // retryable Transport failure -- the billed answer thrown away and asked
    // for again. A Content-Length past the body makes the close an error.
    const std::string body =
        Frame(nlohmann::json::parse(
            R"({"type":"message_start","message":{"id":"msg_1","model":"m","usage":{"input_tokens":1}}})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"done"}})")) +
        Frame(nlohmann::json::parse(R"({"type":"content_block_stop","index":0})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":1}})")) +
        Frame(nlohmann::json::parse(R"({"type":"message_stop"})"));
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                                 "Content-Length: " + std::to_string(body.size() + 100) +
                                 "\r\nConnection: close\r\n\r\n" + body;
    LoopbackHttpServer server({response});
    Request fixture;

    const llm::ChatResponse answer = ProviderFor(server).StreamComplete(
        fixture.request, [](const llm::StreamEvent&) { return true; });

    CHECK(answer.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(answer.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(answer.content[0]).text == "done");
}

TEST_CASE("AnthropicProvider::StreamComplete: a sink throwing while blocks close is classified",
          "[anthropic_provider][invariant]") {
    // Regression: the finish steps caught only AnthropicParseError, so any
    // other exception out of the sink escaped the provider unclassified.
    const std::string body =
        Frame(nlohmann::json::parse(
            R"({"type":"message_start","message":{"id":"msg_1","model":"m","usage":{"input_tokens":1}}})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})")) +
        Frame(nlohmann::json::parse(
            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"part"}})"));
    const auto throwing_stop = [](const llm::StreamEvent& event) -> bool {
        if (std::holds_alternative<llm::ContentBlockStopEvent>(event)) {
            throw std::runtime_error("sink failed");
        }
        return true;
    };

    SECTION("a stream ended without a completion") {
        LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", body)});
        Request fixture;
        CHECK_THROWS_AS(ProviderFor(server).StreamComplete(fixture.request, throwing_stop),
                        llm::LlmError);
    }
    SECTION("a completed stream with a block opened after its stop_reason") {
        std::string whole = body;
        whole += Frame(nlohmann::json::parse(
            R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":1}})"));
        whole += Frame(nlohmann::json::parse(
            R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})"));
        LoopbackHttpServer server({HttpResponseOf(200, "OK", "text/event-stream", whole)});
        Request fixture;
        const auto throwing_late_stop = [](const llm::StreamEvent& event) -> bool {
            const auto* stop = std::get_if<llm::ContentBlockStopEvent>(&event);
            if (stop && stop->block_index == 1) throw std::runtime_error("sink failed");
            return true;
        };
        CHECK_THROWS_AS(ProviderFor(server).StreamComplete(fixture.request, throwing_late_stop),
                        llm::LlmError);
    }
}

TEST_CASE("AnthropicProvider: sampling left out for thinking is said once per model",
          "[anthropic_provider]") {
    const std::string reply =
        R"({"id":"msg_1","type":"message","role":"assistant","model":"served",)"
        R"("content":[{"type":"text","text":"ok"}],"stop_reason":"end_turn",)"
        R"("usage":{"input_tokens":1,"output_tokens":1}})";
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", reply),
                               HttpResponseOf(200, "OK", "application/json", reply),
                               HttpResponseOf(200, "OK", "application/json", reply)});
    auto provider = ProviderFor(server);
    minimal::testing::LogCapture log;
    Request fixture;
    fixture.request.model = "claude-sampling-warned";
    fixture.request.parameters = {{"thinking", {{"type", "adaptive"}}}, {"temperature", 0.3}};
    provider.Complete(fixture.request);
    provider.Complete(fixture.request);
    CHECK(log.Count("claude-sampling-warned") == 1);
    CHECK(log.Count("left out of its requests: temperature") == 1);

    // No thinking: nothing is left out, nothing said.
    fixture.request.model = "claude-sampling-kept";
    fixture.request.parameters = {{"temperature", 0.3}};
    provider.Complete(fixture.request);
    CHECK(log.Count("claude-sampling-kept") == 0);
}

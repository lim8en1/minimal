#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <variant>

#include "anthropic_response.hpp"
#include "anthropic_thinking.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/policy.hpp"

using namespace minimal;
using namespace minimal::provider_anthropic;

TEST_CASE("MapStopReason", "[anthropic_response]") {
    CHECK(MapStopReason("end_turn") == llm::StopReason::EndTurn);
    CHECK(MapStopReason("max_tokens") == llm::StopReason::MaxTokens);
    CHECK(MapStopReason("stop_sequence") == llm::StopReason::StopSequence);
    CHECK(MapStopReason("tool_use") == llm::StopReason::ToolUse);
    CHECK(MapStopReason("refusal") == llm::StopReason::Refusal);
    CHECK(MapStopReason("pause_turn") == llm::StopReason::Unknown);
    CHECK(MapStopReason("something-new") == llm::StopReason::Unknown);
}

TEST_CASE("ParseUsage: direct fields, no nesting", "[anthropic_response]") {
    const auto usage = ParseUsage(nlohmann::json::parse(
        R"({"input_tokens":100,"output_tokens":20,"cache_read_input_tokens":80,)"
        R"("cache_creation_input_tokens":5})"));
    CHECK(usage.input_tokens == 100);
    CHECK(usage.output_tokens == 20);
    CHECK(usage.cache_read_input_tokens == 80);
    CHECK(usage.cache_creation_input_tokens == 5);
}

TEST_CASE("ParseUsage: absent fields default to zero, negative/float values are ignored",
         "[anthropic_response]") {
    const auto usage = ParseUsage(nlohmann::json::parse(R"({"input_tokens":-5})"));
    CHECK(usage.input_tokens == 0);
    CHECK(usage.output_tokens == 0);
}

TEST_CASE("ParseNonStreamingResponse: text and tool_use content", "[anthropic_response]") {
    const auto body = nlohmann::json::parse(R"({
        "id": "msg_1", "model": "claude-opus-5",
        "content": [
            {"type": "text", "text": "here you go"},
            {"type": "tool_use", "id": "toolu_1", "name": "read", "input": {"path": "a.txt"}}
        ],
        "stop_reason": "tool_use",
        "usage": {"input_tokens": 50, "output_tokens": 10}
    })");

    const auto response = ParseNonStreamingResponse(body);
    CHECK(response.id == "msg_1");
    CHECK(response.model == "claude-opus-5");
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    CHECK(response.usage.input_tokens == 50);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "here you go");
    const auto& tool_use = std::get<llm::ToolUseBlock>(response.content[1]);
    CHECK(tool_use.id == "toolu_1");
    CHECK(tool_use.name == "read");
    CHECK(tool_use.input["path"] == "a.txt");
}

TEST_CASE("ParseNonStreamingResponse: thinking blocks are captured, not dropped",
          "[anthropic_response]") {
    const auto body = nlohmann::json::parse(R"({
        "id": "msg_1", "model": "m",
        "content": [
            {"type": "thinking", "thinking": "reasoning...", "signature": "sig"},
            {"type": "redacted_thinking", "data": "encrypted-blob"},
            {"type": "text", "text": "answer"}
        ],
        "stop_reason": "end_turn"
    })");

    const auto response = ParseNonStreamingResponse(body);
    REQUIRE(response.content.size() == 3);
    const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
    CHECK(thinking.text == "reasoning...");
    CHECK(ReadThinkingRecord(thinking).signature == std::optional<std::string>("sig"));
    const auto& redacted = std::get<llm::ThinkingBlock>(response.content[1]);
    CHECK(redacted.text.empty());
    CHECK(ReadThinkingRecord(redacted).data == std::optional<std::string>("encrypted-blob"));
    CHECK(std::get<llm::TextBlock>(response.content[2]).text == "answer");
}

TEST_CASE("ParseNonStreamingResponse: unsigned thinking parses without a signature",
          "[anthropic_response]") {
    const auto body = nlohmann::json::parse(R"({
        "id": "msg_1", "model": "m",
        "content": [{"type": "thinking", "thinking": "reasoning..."}],
        "stop_reason": "end_turn"
    })");

    const auto response = ParseNonStreamingResponse(body);
    REQUIRE(response.content.size() == 1);
    const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
    CHECK(thinking.text == "reasoning...");
    CHECK_FALSE(thinking.provider_data.has_value());
}

TEST_CASE("ParseNonStreamingResponse: missing content array is a parse error",
         "[anthropic_response]") {
    const auto body = nlohmann::json::parse(R"({"id": "msg_1", "model": "m"})");
    CHECK_THROWS_AS(ParseNonStreamingResponse(body), AnthropicParseError);
}

TEST_CASE("ParseNonStreamingResponse: malformed shape raises AnthropicParseError, not a raw "
         "json::exception",
         "[anthropic_response]") {
    const auto body = nlohmann::json::parse(R"({"content": [{"type": "tool_use"}]})");
    CHECK_THROWS_AS(ParseNonStreamingResponse(body), AnthropicParseError);
}

TEST_CASE("ParseNonStreamingResponse: present-but-null fields degrade, as when streaming",
          "[anthropic_response]") {
    // Regression: a null type/text/thinking threw (value() on null) and the
    // whole response failed as a ParseError.
    const auto body = nlohmann::json::parse(R"({"content": [
        {"type": null},
        {"type": "text", "text": null},
        {"type": "text", "text": "kept"},
        {"type": "thinking", "thinking": null}]})");
    const auto response = ParseNonStreamingResponse(body);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "kept");
    CHECK(std::get<llm::ThinkingBlock>(response.content[1]).text.empty());
}

TEST_CASE("ParseNonStreamingResponse: a null or non-object tool input is no arguments",
          "[anthropic_response]") {
    // Regression: `"input": null` (or a string) was kept verbatim.
    const auto body = nlohmann::json::parse(R"({"content": [
        {"type": "tool_use", "id": "a", "name": "read", "input": null},
        {"type": "tool_use", "id": "b", "name": "read", "input": "x"}]})");
    const auto response = ParseNonStreamingResponse(body);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ToolUseBlock>(response.content[0]).input == nlohmann::json::object());
    CHECK(std::get<llm::ToolUseBlock>(response.content[1]).input == nlohmann::json::object());
}

namespace {

// `levels` nested arrays, valid JSON: past kMaxJsonDepth at kMaxJsonDepth + 1.
std::string Nested(std::size_t levels) {
    return std::string(levels, '[') + std::string(levels, ']');
}

}  // namespace

TEST_CASE("ParseNonStreamingResponseBody: a tool input past the depth limit keeps the call, marked",
          "[anthropic_response][malformed_tool_call]") {
    // This wire carries tool input as a JSON value, so the whole-body guard
    // used to refuse the response -- its text and its other calls with it.
    const std::string deep = Nested(llm::kMaxJsonDepth + 1);
    const std::string body =
        R"({"id":"msg_1","content":[{"type":"text","text":"writing it"},)"
        R"({"type":"tool_use","id":"toolu_1","name":"write","input":{"a":)" + deep + "}},"
        R"({"type":"tool_use","id":"toolu_2","name":"read","input":{"path":"[[{"}},)"
        R"({"type":"tool_use","id":"toolu_3","name":"write","input":)" + deep + "}],"
        R"("stop_reason":"tool_use","usage":{"input_tokens":7}})";

    const auto response = ParseNonStreamingResponseBody(body);

    CHECK(response.id == "msg_1");
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    CHECK(response.usage.input_tokens == 7);
    REQUIRE(response.content.size() == 4);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "writing it");
    for (const std::size_t at : {std::size_t{1}, std::size_t{3}}) {
        const auto& use = std::get<llm::ToolUseBlock>(response.content[at]);
        INFO(use.id);
        CHECK(use.input == nlohmann::json::object());
        CHECK(use.input_too_deep);
        REQUIRE(use.malformed_input.has_value());
        CHECK(use.malformed_input->find("the limit is 512") != std::string::npos);
    }
    // A string holding brackets is not nesting; the sibling runs as sent.
    const auto& sibling = std::get<llm::ToolUseBlock>(response.content[2]);
    CHECK_FALSE(sibling.input_too_deep);
    CHECK_FALSE(sibling.malformed_input.has_value());
    CHECK(sibling.input == nlohmann::json{{"path", "[[{"}});
}

TEST_CASE("ParseNonStreamingResponseBody: depth within the limit parses as before",
          "[anthropic_response]") {
    const std::string body =
        R"({"content":[{"type":"tool_use","id":"t","name":"n","input":{"a":)" +
        Nested(llm::kMaxJsonDepth - 4) + "}}]}";
    const auto response = ParseNonStreamingResponseBody(body);
    REQUIRE(response.content.size() == 1);
    const auto& use = std::get<llm::ToolUseBlock>(response.content[0]);
    CHECK_FALSE(use.input_too_deep);
    CHECK(use.input.contains("a"));
}

TEST_CASE("ParseNonStreamingResponseBody: past the depth limit outside a tool input is refused",
          "[anthropic_response]") {
    const std::string deep = Nested(llm::kMaxJsonDepth + 1);
    for (const std::string& body : {
             // Outside the content array.
             R"({"content":[],"usage":)" + deep + "}",
             // In a block, but not its input.
             R"({"content":[{"type":"tool_use","id":"t","name":"n","extra":)" + deep + "}]}",
             // An `input` on a block that is not a tool call.
             R"({"content":[{"type":"text","text":"x","input":)" + deep + "}]}",
             // An escaped key: decoding it is the parser's job, not the scan's.
             R"({"content":[{"type":"tool_use","id":"t","name":"n","inp\u0075t":)" + deep + "}]}",
             // A top level that is not an object.
             "[" + deep + "]",
             // Unbalanced.
             R"({"content":[{"type":"tool_use","id":"t","name":"n","input":)" +
                 std::string(llm::kMaxJsonDepth + 1, '['),
         }) {
        INFO(body.substr(0, 80));
        CHECK_THROWS_AS(ParseNonStreamingResponseBody(body), AnthropicParseError);
    }
}

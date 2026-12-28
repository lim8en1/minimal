#include <catch2/catch_test_macros.hpp>

#include "openai_response.hpp"

#include <limits>
#include <string>

#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/policy.hpp"

using namespace minimal;
using namespace minimal::provider_openai;

TEST_CASE("ParseNonStreamingResponse: plain text completion", "[openai_response]") {
    auto body = nlohmann::json::parse(R"({
        "id": "chatcmpl-1", "model": "gpt-4o-mini",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant", "content": "hello"}}]
    })");

    llm::ChatResponse response = ParseNonStreamingResponse(body);

    CHECK(response.id == "chatcmpl-1");
    CHECK(response.model == "gpt-4o-mini");
    CHECK(response.stop_reason == llm::StopReason::EndTurn);
    REQUIRE(response.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "hello");
}

TEST_CASE("ParseNonStreamingResponse: tool-call completion", "[openai_response]") {
    auto body = nlohmann::json::parse(R"({
        "id": "chatcmpl-2", "model": "gpt-4o-mini",
        "choices": [{"finish_reason": "tool_calls", "message": {"role": "assistant", "content": null,
            "tool_calls": [{"id": "call_1", "type": "function",
                             "function": {"name": "read", "arguments": "{\"path\":\"a.txt\"}"}}]}}]
    })");

    llm::ChatResponse response = ParseNonStreamingResponse(body);

    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    REQUIRE(response.content.size() == 1);
    const auto& block = std::get<llm::ToolUseBlock>(response.content[0]);
    CHECK(block.id == "call_1");
    CHECK(block.name == "read");
    CHECK(block.input == nlohmann::json{{"path", "a.txt"}});
}

TEST_CASE("ParseNonStreamingResponse: reasoning_content becomes a ThinkingBlock before the text",
          "[openai_response]") {
    // DeepSeek/GLM-style backends report reasoning on the message itself.
    // Without capture the reasoning was dropped outright in the non-streaming
    // path -- nothing persisted, nothing to show in the client.
    auto body = nlohmann::json::parse(R"({
        "id": "chatcmpl-r1", "model": "deepseek-r1",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning_content": "let me think", "content": "the answer"}}]
    })");

    llm::ChatResponse response = ParseNonStreamingResponse(body);

    REQUIRE(response.content.size() == 2);
    const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
    CHECK(thinking.text == "let me think");
    CHECK_FALSE(thinking.provider_data.has_value());
    CHECK(std::get<llm::TextBlock>(response.content[1]).text == "the answer");
}

TEST_CASE("ParseNonStreamingResponse: reasoning under either name, reasoning_content first; empty "
          "and null tolerated", "[openai_response]") {
    // `reasoning` (newer vLLM, Ollama, Groq, LM Studio) needs no dialect.
    auto other = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning": "hmm", "content": "ok"}}]
    })");
    llm::ChatResponse response = ParseNonStreamingResponse(other);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(response.content[0]).text == "hmm");
    CHECK(std::get<llm::TextBlock>(response.content[1]).text == "ok");

    // Both: the plain protocol's spelling wins, and they are never joined.
    auto both = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning_content": "this", "reasoning": "not this", "content": "ok"}}]
    })");
    response = ParseNonStreamingResponse(both);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(response.content[0]).text == "this");

    // A null reasoning_content is absent: `reasoning` beside it is read.
    auto nulled_first = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning_content": null, "reasoning": "hmm", "content": "ok"}}]
    })");
    response = ParseNonStreamingResponse(nulled_first);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(response.content[0]).text == "hmm");

    // Empty reasoning: no phantom block.
    auto empty = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning_content": "", "content": "ok"}}]
    })");
    response = ParseNonStreamingResponse(empty);
    REQUIRE(response.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "ok");

    // Null reasoning: absent-equivalent, no crash.
    auto nulled = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning_content": null, "content": "ok"}}]
    })");
    response = ParseNonStreamingResponse(nulled);
    REQUIRE(response.content.size() == 1);
}

namespace {

// Spells reasoning "thoughts" and reports cache hits flat as "hits".
class OddDialect final : public Dialect {
public:
    std::optional<ext::provider_openai::ReasoningPiece> ReadReasoning(
        const nlohmann::json& message) const override {
        ext::provider_openai::ReasoningPiece piece;
        if (message.contains("thoughts") && message.at("thoughts").is_string()) {
            piece.text = message.at("thoughts").get<std::string>();
        }
        return piece;
    }
    void ReadUsageExtras(const nlohmann::json& usage_json, llm::Usage& usage) const override {
        if (usage.cache_read_input_tokens == 0 && usage_json.contains("hits")) {
            usage.cache_read_input_tokens = usage_json.at("hits").get<int>();
        }
    }
};

}  // namespace

TEST_CASE("ParseNonStreamingResponse: a dialect's reasoning spelling and usage extras",
          "[openai_response][dialect]") {
    OddDialect dialect;
    auto body = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "thoughts": "hmm", "reasoning_content": "not this", "content": "ok"}}],
        "usage": {"prompt_tokens": 100, "completion_tokens": 5, "hits": 30}
    })");
    const llm::ChatResponse response = ParseNonStreamingResponse(body, dialect);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(response.content[0]).text == "hmm");
    // The dialect's cached count comes out of input, as OpenAI's does.
    CHECK(response.usage.cache_read_input_tokens == 30);
    CHECK(response.usage.input_tokens == 70);
}

TEST_CASE("MapFinishReason", "[openai_response]") {
    CHECK(MapFinishReason("stop") == llm::StopReason::EndTurn);
    CHECK(MapFinishReason("length") == llm::StopReason::MaxTokens);
    CHECK(MapFinishReason("tool_calls") == llm::StopReason::ToolUse);
    CHECK(MapFinishReason("function_call") == llm::StopReason::ToolUse);
    CHECK(MapFinishReason("content_filter") == llm::StopReason::ContentFilter);
    CHECK(MapFinishReason("something_new") == llm::StopReason::Unknown);
}

TEST_CASE("ParseUsage: cached tokens are split out of input, Anthropic-convention", "[openai_response]") {
    // prompt_tokens INCLUDES the cached tokens (OpenAI semantics); ParseUsage
    // normalizes to the Anthropic convention (input_tokens = UNCACHED prompt)
    // that cost_model's input+cache_read pricing and the token totals assume.
    // Without the subtraction a cached turn is billed twice: full input rate
    // plus cache-read rate on the same tokens.
    auto usage_json = nlohmann::json::parse(R"({
        "prompt_tokens": 100, "completion_tokens": 20,
        "prompt_tokens_details": {"cached_tokens": 40}
    })");

    llm::Usage usage = ParseUsage(usage_json);

    CHECK(usage.input_tokens == 60);  // 100 prompt - 40 cached
    CHECK(usage.output_tokens == 20);
    CHECK(usage.cache_read_input_tokens == 40);
    CHECK(usage.cache_creation_input_tokens == 0);
}

TEST_CASE("ParseUsage: the plain protocol reads only OpenAI's cached-token field",
          "[openai_response]") {
    const auto usage = ParseUsage(nlohmann::json::parse(
        R"({"prompt_tokens": 100, "completion_tokens": 5, "prompt_cache_hit_tokens": 30})"));
    CHECK(usage.cache_read_input_tokens == 0);
    CHECK(usage.input_tokens == 100);
}

TEST_CASE("ParseNonStreamingResponse: missing choices throws OpenAiParseError", "[openai_response]") {
    auto body = nlohmann::json::parse(R"({"id": "chatcmpl-3", "model": "m", "choices": []})");
    CHECK_THROWS_AS(ParseNonStreamingResponse(body), OpenAiParseError);
}

TEST_CASE("ParseNonStreamingResponse: unparsable tool-call arguments keep the call, marked",
          "[openai_response][malformed_tool_call]") {
    // Thrown, the parse error failed the whole response and no retry fixed
    // it; kept, the loop answers the call with an error the model acts on.
    auto body = nlohmann::json::parse(R"({
        "id": "chatcmpl-4", "model": "m",
        "choices": [{"finish_reason": "tool_calls", "message": {"role": "assistant", "content": null,
            "tool_calls": [{"id": "call_1", "type": "function",
                             "function": {"name": "read", "arguments": "not json"}}]}}]
    })");
    const llm::ChatResponse response = ParseNonStreamingResponse(body);
    REQUIRE(response.content.size() == 1);
    const auto& block = std::get<llm::ToolUseBlock>(response.content[0]);
    CHECK(block.id == "call_1");
    CHECK(block.name == "read");
    CHECK(block.input == nlohmann::json::object());
    REQUIRE(block.malformed_input.has_value());
    CHECK(block.malformed_input->find("of 8 received") != std::string::npos);
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
}

TEST_CASE("finish_reason: refusal maps to StopReason::Refusal, not Unknown",
          "[openai_response][invariant]") {
    // The enum value existed, had a wire mapping and a hook name -- and was
    // produced by nothing: refusals degraded to Unknown and surfaced as a
    // generic truncation.
    const auto body = nlohmann::json::parse(
        R"({"id":"c","model":"m","choices":[{"index":0,"message":{"role":"assistant","content":null},"finish_reason":"refusal"}]})");
    const llm::ChatResponse response = ParseNonStreamingResponse(body);
    CHECK(response.stop_reason == llm::StopReason::Refusal);
}

TEST_CASE("non-streaming parse: present-but-null fields degrade, never throw",
          "[openai_response][invariant]") {
    // value(key, default) only defaults on ABSENCE: `"usage": null` threw a
    // type_error that became a non-retryable ParseError, killing the whole
    // turn. The streaming path guarded these exact fields -- the asymmetry was
    // the proof it was known.
    const auto null_usage = nlohmann::json::parse(
        R"({"id":"c","model":"m","choices":[{"index":0,"message":{"role":"assistant","content":"hi"},"finish_reason":"stop"}],"usage":null})");
    llm::ChatResponse response;
    REQUIRE_NOTHROW(response = ParseNonStreamingResponse(null_usage));
    CHECK(response.usage.input_tokens == 0);
    CHECK(response.usage.output_tokens == 0);

    const auto null_finish = nlohmann::json::parse(
        R"({"id":"c","model":"m","choices":[{"index":0,"message":{"role":"assistant","content":"hi"},"finish_reason":null}]})");
    REQUIRE_NOTHROW(response = ParseNonStreamingResponse(null_finish));
    CHECK(response.stop_reason == llm::StopReason::Unknown);

    const auto null_ids = nlohmann::json::parse(
        R"({"id":null,"model":null,"choices":[{"index":0,"message":{"role":"assistant","content":"hi"},"finish_reason":"stop"}]})");
    REQUIRE_NOTHROW(response = ParseNonStreamingResponse(null_ids));
    CHECK(response.id.empty());
}

TEST_CASE("ParseUsage: negative, fractional and absurd token counts are refused, not truncated",
          "[openai_response]") {
    const auto negative = nlohmann::json{{"prompt_tokens", -5}, {"completion_tokens", 10}};
    const llm::Usage negative_usage = ParseUsage(negative);
    CHECK(negative_usage.input_tokens == 0);  // not -5 poisoning the occupancy
    CHECK(negative_usage.output_tokens == 10);

    const auto fractional = nlohmann::json{{"prompt_tokens", 4096.7}};
    CHECK(ParseUsage(fractional).input_tokens == 0);  // the InheritNumber bug class

    const auto huge = nlohmann::json{{"completion_tokens", 9999999999999LL}};
    CHECK(ParseUsage(huge).output_tokens == std::numeric_limits<int>::max());
}

TEST_CASE("ParseNonStreamingResponse: OpenAI's refusal shape is kept and reported",
          "[openai_response][invariant]") {
    // On the wire a refusal is `message.refusal` with content null and
    // finish_reason "stop": read only as finish_reason, it was an empty
    // successful turn -- nothing shown, nothing persisted.
    const auto body = nlohmann::json::parse(
        R"({"id":"c","model":"m","choices":[{"index":0,"message":{"role":"assistant","content":null,"refusal":"I can't help with that."},"finish_reason":"stop"}]})");
    const llm::ChatResponse response = ParseNonStreamingResponse(body);
    CHECK(response.stop_reason == llm::StopReason::Refusal);
    REQUIRE(response.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "I can't help with that.");

    // A null refusal is the ordinary answer.
    const auto plain = nlohmann::json::parse(
        R"({"choices":[{"message":{"content":"hi","refusal":null},"finish_reason":"stop"}]})");
    CHECK(ParseNonStreamingResponse(plain).stop_reason == llm::StopReason::EndTurn);
}

TEST_CASE("ParseNonStreamingResponse: the legacy function_call shape becomes a tool call",
          "[openai_response][invariant]") {
    // finish_reason "function_call" mapped to ToolUse while message
    // .function_call went unread: ToolUse with no call, and the turn ended
    // as a silent empty success.
    const auto body = nlohmann::json::parse(
        R"({"id":"chatcmpl-9","model":"m","choices":[{"message":{"role":"assistant","content":null,
            "function_call":{"name":"read","arguments":"{\"path\":\"a\"}"}},"finish_reason":"function_call"}]})");
    const llm::ChatResponse response = ParseNonStreamingResponse(body);
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
    REQUIRE(response.content.size() == 1);
    const auto& call = std::get<llm::ToolUseBlock>(response.content[0]);
    CHECK(call.id == "call_chatcmpl-9_0");
    CHECK(call.name == "read");
    CHECK(call.input == nlohmann::json{{"path", "a"}});

    // No response id: still an id, unique enough to answer.
    const auto anonymous = nlohmann::json::parse(
        R"({"choices":[{"message":{"function_call":{"name":"read","arguments":"{}"}},"finish_reason":"function_call"}]})");
    const llm::ChatResponse anonymous_response = ParseNonStreamingResponse(anonymous);
    const auto& anonymous_call = std::get<llm::ToolUseBlock>(anonymous_response.content.at(0));
    CHECK(anonymous_call.id.rfind("call_", 0) == 0);
    CHECK(anonymous_call.id.size() > std::string("call__0").size());
}

TEST_CASE("ParseNonStreamingResponse: several calls, and calls without an id or name",
          "[openai_response]") {
    const auto body = nlohmann::json::parse(R"({"id":"c","choices":[{"finish_reason":"tool_calls",
        "message":{"content":null,"tool_calls":[
            {"id":"call_1","type":"function","function":{"name":"read","arguments":"{\"a\":1}"}},
            {"id":"","type":"function","function":{"name":"read","arguments":"{}"}},
            {"id":null,"type":"function","function":{"name":"read","arguments":"{}"}},
            {"id":"call_4","type":"function","function":{"name":"","arguments":"{}"}},
            {"id":"call_5","type":"function","function":{"name":"grep","arguments":"{\"b\":2}"}}]}}]})");
    const llm::ChatResponse response = ParseNonStreamingResponse(body);
    // The streaming reassembler's rule: an unrunnable call is dropped, not
    // sent to ToolExecutor as `unknown tool: `.
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ToolUseBlock>(response.content[0]).id == "call_1");
    CHECK(std::get<llm::ToolUseBlock>(response.content[1]).id == "call_5");
    CHECK(std::get<llm::ToolUseBlock>(response.content[1]).input == nlohmann::json{{"b", 2}});
}

TEST_CASE("ParseNonStreamingResponse: deeply nested arguments keep the call, marked, unparsed",
          "[openai_response][invariant][malformed_tool_call]") {
    // The arguments are a JSON string inside the body, so the body's own
    // depth guard skipped them; parsed unguarded they overflowed the stack.
    // Refused as a ParseError they failed the whole turn; kept and marked,
    // the loop answers the call and the model can send flatter arguments.
    const std::string deep(llm::kMaxJsonDepth * 4, '[');
    nlohmann::json body = nlohmann::json::parse(
        R"({"choices":[{"finish_reason":"tool_calls","message":{"tool_calls":[
            {"id":"call_1","function":{"name":"read","arguments":""}},
            {"id":"call_2","function":{"name":"read","arguments":"{\"path\":\"a\"}"}}]}}]})");
    body["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] = deep;
    const llm::ChatResponse response = ParseNonStreamingResponse(body);
    REQUIRE(response.content.size() == 2);
    const auto& block = std::get<llm::ToolUseBlock>(response.content[0]);
    CHECK(block.id == "call_1");
    CHECK(block.input == nlohmann::json::object());
    CHECK(block.input_too_deep);
    REQUIRE(block.malformed_input.has_value());
    CHECK(block.malformed_input->find(std::to_string(llm::kMaxJsonDepth)) != std::string::npos);
    // The other call is untouched.
    const auto& other = std::get<llm::ToolUseBlock>(response.content[1]);
    CHECK(other.input == nlohmann::json{{"path", "a"}});
    CHECK_FALSE(other.malformed_input.has_value());
    CHECK(response.stop_reason == llm::StopReason::ToolUse);
}

TEST_CASE("ParseNonStreamingResponse: an in-band failure is the backend's error, classified",
          "[openai_response][invariant]") {
    // A 200 carrying {"error": ...} reported `key 'choices' not found`.
    const auto error_body = nlohmann::json::parse(
        R"({"error":{"message":"Rate limit exceeded","code":"rate_limit_exceeded"}})");
    try {
        ParseNonStreamingResponse(error_body);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::RateLimit);
        CHECK(std::string(error.what()) == "Rate limit exceeded");
    }

    // finish_reason "error" with no error object: not a completion.
    const auto finish_error = nlohmann::json::parse(
        R"({"choices":[{"message":{"content":"partial"},"finish_reason":"error"}]})");
    try {
        ParseNonStreamingResponse(finish_error);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::ServerError);
    }
}

TEST_CASE("ParseNonStreamingResponse: a reply with nothing in it is not accepted",
          "[openai_response]") {
    // {"message":{}} and no finish_reason ended the turn as an empty success.
    CHECK_THROWS_AS(ParseNonStreamingResponse(nlohmann::json::parse(R"({"choices":[{"message":{}}]})")),
                    OpenAiParseError);
    // An empty reply WITH a reason is the backend's answer, and stands.
    CHECK_NOTHROW(ParseNonStreamingResponse(
        nlohmann::json::parse(R"({"choices":[{"message":{},"finish_reason":"length"}]})")));
}

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "anthropic_request.hpp"
#include "anthropic_thinking.hpp"

using namespace minimal;
using namespace minimal::provider_anthropic;

namespace {

// ChatRequest BORROWS its messages (see chat.hpp) -- same fixture shape as
// provider-openai's tests, for the same reason: a copy would leave the span
// pointing at the original's buffer.
struct Fixture {
    std::vector<llm::Message> messages;
    llm::ChatRequest request;

    explicit Fixture(std::vector<llm::Message> m) : messages(std::move(m)) {
        request.messages = messages;
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    Fixture(Fixture&& other) noexcept
        : messages(std::move(other.messages)), request(std::move(other.request)) {
        request.messages = messages;
    }
};

// A block as the provider hands it to the loop: stamped with the model
// every fixture here requests.
llm::ThinkingBlock Stamped(llm::ThinkingBlock block, std::string model = "claude-opus-5") {
    block.producer = std::move(model);
    return block;
}

Fixture BaseRequest() {
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;
    return fixture;
}

nlohmann::json ParseBody(const llm::ChatRequest& request) {
    return nlohmann::json::parse(BuildRequestBody(request, /*stream=*/false));
}

}  // namespace

TEST_CASE("BuildRequestBody: max_tokens is required", "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.max_tokens.reset();
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false), std::invalid_argument);
}

TEST_CASE("BuildRequestBody: structural fields always win over parameters", "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.parameters = {{"model", "bogus"}, {"temperature", 0.7}, {"stream", true}};
    request.stream = false;

    const nlohmann::json body = ParseBody(request);

    CHECK(body["model"] == "claude-opus-5");
    CHECK(body["temperature"] == 0.7);  // untouched pass-through knob survives
    CHECK(body["stream"] == false);     // the `stream` PARAMETER passed to BuildRequestBody wins
}

TEST_CASE("BuildRequestBody: system is a one-element block array with a cache breakpoint",
         "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.system = "you are terse";

    const nlohmann::json body = ParseBody(fixture.request);

    REQUIRE(body["system"].is_array());
    REQUIRE(body["system"].size() == 1);
    CHECK(body["system"][0]["type"] == "text");
    CHECK(body["system"][0]["text"] == "you are terse");
    CHECK(body["system"][0]["cache_control"]["type"] == "ephemeral");
    CHECK_FALSE(body["system"][0]["cache_control"].contains("ttl"));   // default 5-minute TTL
}

TEST_CASE("BuildRequestBody: no system field at all when ChatRequest::system is unset",
         "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    const nlohmann::json body = ParseBody(fixture.request);
    CHECK_FALSE(body.contains("system"));
}

TEST_CASE("BuildRequestBody: cache_ttl in parameters sets the system block's ttl and is "
         "consumed, not passed through",
         "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.system = "sys";
    fixture.request.parameters = {{"cache_ttl", "1h"}};

    const nlohmann::json body = ParseBody(fixture.request);

    CHECK(body["system"][0]["cache_control"]["ttl"] == "1h");
    // The conversation-tail breakpoint carries it too: a 5m tail would expire
    // across exactly the long gaps a 1h setting exists for.
    CHECK(body["cache_control"]["ttl"] == "1h");
    CHECK_FALSE(body.contains("cache_ttl"));   // never a real top-level Anthropic field
}

TEST_CASE("BuildRequestBody: top-level automatic cache_control is always attached",
         "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    const nlohmann::json body = ParseBody(fixture.request);
    CHECK(body["cache_control"]["type"] == "ephemeral");
    CHECK_FALSE(body["cache_control"].contains("ttl"));  // default 5-minute TTL
}

TEST_CASE("BuildRequestBody: a thinking budget is refit to this request's max_tokens",
          "[anthropic_request]") {
    // The variant's budget was derived against the model's full cap; the
    // request builder shrinks max_tokens as the context fills, and the API
    // rejects budget_tokens >= max_tokens.
    Fixture fixture = BaseRequest();
    fixture.request.parameters = {{"thinking", {{"type", "enabled"}, {"budget_tokens", 16384}}}};

    fixture.request.max_tokens = 64000;
    CHECK(ParseBody(fixture.request)["thinking"]["budget_tokens"] == 16384);  // fits: untouched

    fixture.request.max_tokens = 8000;
    CHECK(ParseBody(fixture.request)["thinking"]["budget_tokens"] == 8000 - 1024);

    fixture.request.max_tokens = 2047;  // not even the 1024 minimum fits
    CHECK_FALSE(ParseBody(fixture.request).contains("thinking"));
}

TEST_CASE("BuildRequestBody: a request that forces a tool call goes without thinking",
          "[anthropic_request]") {
    // The API refuses thinking with a forced call; a tool_choice final
    // preset forces exactly one request of a turn, its reminder.
    Fixture fixture = BaseRequest();
    fixture.request.max_tokens = 64000;
    fixture.request.parameters = {{"thinking", {{"type", "adaptive"}}}};
    fixture.request.tools.push_back(llm::ToolDefinition{"submit", "d", nlohmann::json::object()});

    CHECK(ParseBody(fixture.request).contains("thinking"));  // auto: kept
    fixture.request.tool_choice.kind = llm::ToolChoiceKind::Required;
    const nlohmann::json forced = ParseBody(fixture.request);
    CHECK_FALSE(forced.contains("thinking"));
    CHECK(forced["tool_choice"]["type"] == "any");
    fixture.request.tool_choice = {llm::ToolChoiceKind::Specific, "submit"};
    CHECK_FALSE(ParseBody(fixture.request).contains("thinking"));
}

TEST_CASE("BuildRequestBody: thinking wins over the sampling values it refuses",
          "[anthropic_request]") {
    // An @effort variant turns thinking on; the API then takes temperature
    // only at 1, top_p only from 0.95 to 1, and no top_k -- a preset's other
    // values would fail every request.
    Fixture fixture = BaseRequest();
    fixture.request.parameters = {{"thinking", {{"type", "adaptive"}}},
                                  {"output_config", {{"effort", "high"}}},
                                  {"temperature", 0.3},
                                  {"top_p", 0.5},
                                  {"top_k", 40}};
    const nlohmann::json body = ParseBody(fixture.request);
    CHECK(body["thinking"]["type"] == "adaptive");
    CHECK(body["output_config"]["effort"] == "high");
    CHECK_FALSE(body.contains("temperature"));
    CHECK_FALSE(body.contains("top_p"));
    CHECK_FALSE(body.contains("top_k"));
    CHECK((SamplingDroppedForThinking(fixture.request) ==
           std::vector<std::string>{"temperature", "top_k", "top_p"}));

    // The values thinking takes stay.
    fixture.request.parameters["temperature"] = 1;
    fixture.request.parameters["top_p"] = 0.95;
    const nlohmann::json allowed = ParseBody(fixture.request);
    CHECK(allowed["temperature"] == 1);
    CHECK(allowed["top_p"] == 0.95);
    CHECK((SamplingDroppedForThinking(fixture.request) == std::vector<std::string>{"top_k"}));
}

TEST_CASE("BuildRequestBody: without thinking the sampling values pass through",
          "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.parameters = {{"temperature", 0.3}, {"top_p", 0.5}, {"top_k", 40}};
    const auto check_kept = [&] {
        const nlohmann::json body = ParseBody(fixture.request);
        CHECK(body["temperature"] == 0.3);
        CHECK(body["top_p"] == 0.5);
        CHECK(body["top_k"] == 40);
        CHECK(SamplingDroppedForThinking(fixture.request).empty());
    };
    check_kept();
    // Thinking off, or left out for a forced call, is no thinking either.
    fixture.request.parameters["thinking"] = {{"type", "disabled"}};
    check_kept();
    // A budget the output cap cannot fit is left out, and thinking with it.
    fixture.request.parameters["thinking"] = {{"type", "enabled"}, {"budget_tokens", 4096}};
    check_kept();
    fixture.request.parameters["thinking"] = {{"type", "adaptive"}};
    fixture.request.tools.push_back(llm::ToolDefinition{"submit", "d", nlohmann::json::object()});
    fixture.request.tool_choice.kind = llm::ToolChoiceKind::Required;
    check_kept();
}

TEST_CASE("BuildRequestBody: adaptive thinking passes through whatever max_tokens is",
          "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.max_tokens = 1500;
    fixture.request.parameters = {{"thinking", {{"type", "adaptive"}}},
                                  {"output_config", {{"effort", "high"}}}};
    const nlohmann::json body = ParseBody(fixture.request);
    CHECK(body["thinking"]["type"] == "adaptive");
    CHECK(body["output_config"]["effort"] == "high");
}

TEST_CASE("BuildRequestBody: consecutive same-role messages are merged into one wire message",
         "[anthropic_request]") {
    // Anthropic enforces strict user/assistant alternation; two adjacent User
    // llm::Messages (e.g. a compaction summary followed by a kept message)
    // must become ONE wire message with a two-item content array, not two
    // consecutive "role":"user" messages the API would refuse.
    Fixture fixture({
        llm::Message{llm::Role::User, {llm::TextBlock{"first"}}},
        llm::Message{llm::Role::User, {llm::TextBlock{"second"}}},
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"reply"}}},
    });
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    const auto& messages = body["messages"];

    REQUIRE(messages.size() == 2);   // merged user pair, then the assistant reply
    CHECK(messages[0]["role"] == "user");
    REQUIRE(messages[0]["content"].size() == 2);
    CHECK(messages[0]["content"][0]["text"] == "first");
    CHECK(messages[0]["content"][1]["text"] == "second");
    CHECK(messages[1]["role"] == "assistant");
    CHECK(messages[1]["content"][0]["text"] == "reply");
}

TEST_CASE("BuildRequestBody: tool_use content carries a nested JSON object input, not a string",
         "[anthropic_request]") {
    llm::ToolUseBlock tool_use;
    tool_use.id = "toolu_1";
    tool_use.name = "read";
    tool_use.input = {{"path", "a.txt"}};
    Fixture fixture({llm::Message{llm::Role::Assistant, {tool_use}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    const auto& block = body["messages"][0]["content"][0];
    CHECK(block["type"] == "tool_use");
    CHECK(block["id"] == "toolu_1");
    CHECK(block["input"]["path"] == "a.txt");   // an object, not a stringified one
}

TEST_CASE("BuildRequestBody: tool_result carries is_error and joined text content",
         "[anthropic_request]") {
    llm::ToolResultBlock result;
    result.tool_use_id = "toolu_1";
    result.content = {llm::TextBlock{"boom"}};
    result.is_error = true;
    Fixture fixture({llm::Message{llm::Role::User, {result}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    const auto& block = body["messages"][0]["content"][0];
    CHECK(block["type"] == "tool_result");
    CHECK(block["tool_use_id"] == "toolu_1");
    CHECK(block["content"] == "boom");
    CHECK(block["is_error"] == true);
}

TEST_CASE("BuildRequestBody: a tool_result's display payload never reaches the model",
         "[anthropic_request][invariant]") {
    llm::ToolResultBlock result;
    result.tool_use_id = "toolu_1";
    result.content = {llm::TextBlock{"replaced 1 occurrence"}};
    result.display = {{"kind", "diff"}, {"path", "DISPLAY_SENTINEL"}};
    Fixture fixture({llm::Message{llm::Role::User, {result}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    CHECK(body.dump().find("DISPLAY_SENTINEL") == std::string::npos);
    CHECK_FALSE(body["messages"][0]["content"][0].contains("display"));
}

TEST_CASE("BuildRequestBody: a whitespace-only tool result serializes as a marker, "
         "never as trimmable-to-empty content", "[anthropic_request][invariant]") {
    // Same rule and same reason as openai_request's variant: the store can
    // hold a whitespace-only result from before the executor's guard existed,
    // and the API trims it to empty and rejects the request. The wire is the
    // last line of defense for a row the session cannot rewrite.
    llm::ToolResultBlock result;
    result.tool_use_id = "toolu_1";
    result.content = {llm::TextBlock{"\n"}};
    Fixture fixture({llm::Message{llm::Role::User, {result}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    const auto& block = body["messages"][0]["content"][0];
    CHECK(block["type"] == "tool_result");
    CHECK(block["content"] == "(no output)");
}

TEST_CASE("BuildRequestBody: whitespace-only text blocks are dropped, never sent blank",
          "[anthropic_request][invariant]") {
    // The API rejects them ("text content blocks must contain non-whitespace
    // text"), and a persisted one is resent on every later request. A turn
    // left with nothing is skipped like any fully-dropped message, so its
    // neighbors still alternate.
    llm::ToolUseBlock tool_use;
    tool_use.id = "toolu_1";
    tool_use.name = "read";
    tool_use.input = nlohmann::json::object();
    Fixture fixture({
        llm::Message{llm::Role::User, {llm::TextBlock{"go"}}},
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"\n\n"}, tool_use}},
    });
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];
    REQUIRE(messages.size() == 2);
    REQUIRE(messages[1]["content"].size() == 1);
    CHECK(messages[1]["content"][0]["type"] == "tool_use");

    Fixture blank({
        llm::Message{llm::Role::User, {llm::TextBlock{"one"}}},
        llm::Message{llm::Role::Assistant, {llm::TextBlock{" \n"}}},
        llm::Message{llm::Role::User, {llm::TextBlock{"two"}}},
    });
    blank.request.model = "claude-opus-5";
    blank.request.max_tokens = 1024;
    const nlohmann::json folded = ParseBody(blank.request)["messages"];
    REQUIRE(folded.size() == 1);   // the blank turn is gone; the user turns fold
    CHECK(folded[0]["role"] == "user");
    CHECK(folded[0]["content"].size() == 2);
}

TEST_CASE("BuildRequestBody: unsigned thinking blocks are dropped on replay",
          "[anthropic_request]") {
    // An unsigned block cannot be replayed (the API rejects or silently
    // mishandles a resynthesized signature), so it stays dropped.
    Fixture fixture({llm::Message{
        llm::Role::Assistant,
        {Stamped(SignedThinking("reasoning...", std::nullopt)), llm::TextBlock{"answer"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    REQUIRE(body["messages"][0]["content"].size() == 1);
    CHECK(body["messages"][0]["content"][0]["type"] == "text");
}

TEST_CASE("BuildRequestBody: signed thinking blocks replay with their signature",
          "[anthropic_request]") {
    Fixture fixture({llm::Message{
        llm::Role::Assistant,
        {Stamped(SignedThinking("reasoning...", std::string("sig-abc"))), llm::TextBlock{"answer"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    REQUIRE(body["messages"][0]["content"].size() == 2);
    const auto& block = body["messages"][0]["content"][0];
    CHECK(block["type"] == "thinking");
    CHECK(block["thinking"] == "reasoning...");
    CHECK(block["signature"] == "sig-abc");
    // Thinking precedes the message's own text, as the API requires.
    CHECK(body["messages"][0]["content"][1]["type"] == "text");
}

TEST_CASE("BuildRequestBody: thinking replays only to the model that wrote it",
          "[anthropic_request]") {
    // A session that switched Claude models: the old model's signature is no
    // proof to the new one. A block with no producer (stored before blocks
    // were stamped, a migrated row among them) cannot show it is this
    // model's, so it is not sent either.
    const auto block = [](std::string producer, bool redacted) {
        llm::ThinkingBlock thinking =
            redacted ? RedactedThinking("blob") : SignedThinking("r", std::string("sig"));
        thinking.producer = std::move(producer);
        return thinking;
    };
    for (const bool redacted : {false, true}) {
        CAPTURE(redacted);
        for (const auto& [producer, replayed] :
             std::vector<std::pair<std::string, bool>>{
                 {"claude-opus-5", true}, {"", false}, {"claude-sonnet-5", false}}) {
            CAPTURE(producer);
            Fixture fixture({llm::Message{llm::Role::Assistant,
                                          {block(producer, redacted), llm::TextBlock{"answer"}}}});
            fixture.request.model = "claude-opus-5";
            fixture.request.max_tokens = 1024;
            const nlohmann::json content = ParseBody(fixture.request)["messages"][0]["content"];
            CHECK(content.size() == (replayed ? 2u : 1u));
            CHECK(content.back()["type"] == "text");
        }
    }
}

TEST_CASE("BuildRequestBody: redacted thinking replays its data verbatim",
          "[anthropic_request]") {
    Fixture fixture({llm::Message{
        llm::Role::Assistant,
        {Stamped(RedactedThinking("encrypted-blob")), llm::TextBlock{"answer"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    REQUIRE(body["messages"][0]["content"].size() == 2);
    const auto& block = body["messages"][0]["content"][0];
    CHECK(block["type"] == "redacted_thinking");
    CHECK(block["data"] == "encrypted-blob");
    CHECK_FALSE(block.contains("thinking"));
    CHECK_FALSE(block.contains("signature"));
}

TEST_CASE("anthropic thinking: the signature and redacted data live in provider_data",
          "[anthropic_request]") {
    const llm::ThinkingBlock signed_block = SignedThinking("r", std::string("sig"));
    CHECK(signed_block.text == "r");
    REQUIRE(signed_block.provider_data);
    CHECK(nlohmann::json::parse(*signed_block.provider_data) == nlohmann::json{{"signature", "sig"}});
    CHECK(ReadThinkingRecord(signed_block).signature == std::optional<std::string>("sig"));
    CHECK_FALSE(ReadThinkingRecord(signed_block).data);

    const llm::ThinkingBlock redacted = RedactedThinking("blob");
    CHECK(redacted.text.empty());
    REQUIRE(redacted.provider_data);
    CHECK(nlohmann::json::parse(*redacted.provider_data) == nlohmann::json{{"data", "blob"}});
    CHECK(ReadThinkingRecord(redacted).data == std::optional<std::string>("blob"));
    CHECK_FALSE(ReadThinkingRecord(redacted).signature);

    // Unsigned, or an empty signature or blob: no record at all.
    CHECK_FALSE(SignedThinking("r", std::nullopt).provider_data);
    CHECK_FALSE(SignedThinking("r", std::string()).provider_data);
    CHECK_FALSE(RedactedThinking("").provider_data);

    // Bytes that are not UTF-8 are replaced, never thrown.
    const llm::ThinkingBlock mangled = SignedThinking("r", std::string("sig\xff"));
    REQUIRE(mangled.provider_data);
    CHECK(ReadThinkingRecord(mangled).signature == std::optional<std::string>("sig\xef\xbf\xbd"));

    // What this plugin did not write reads as no record.
    for (const std::string& foreign : {std::string(R"([{"type":"reasoning.text","signature":"s"}])"),
                                      std::string("not json"), std::string(R"({"signature":7})"),
                                      std::string(R"({"signature":"","data":""})"), std::string()}) {
        CAPTURE(foreign);
        llm::ThinkingBlock block{"r"};
        block.provider_data = foreign;
        const ThinkingRecord record = ReadThinkingRecord(block);
        CHECK_FALSE(record.signature);
        CHECK_FALSE(record.data);
    }
}

TEST_CASE("BuildRequestBody: thinking with no record of this plugin's is not replayed",
          "[anthropic_request]") {
    // Another platform's record under a matching model name, an empty
    // signature, and a block a stream guard edited (producer and record
    // cleared) all have nothing the API would verify.
    llm::ThinkingBlock foreign{"r", "claude-opus-5",
                               std::string(R"([{"type":"reasoning.text","signature":"s"}])")};
    llm::ThinkingBlock empty_signature = SignedThinking("r", std::string());
    empty_signature.producer = "claude-opus-5";
    llm::ThinkingBlock edited{"r edited"};
    for (const auto& block : {foreign, empty_signature, edited}) {
        Fixture fixture({llm::Message{llm::Role::Assistant, {block, llm::TextBlock{"answer"}}}});
        fixture.request.model = "claude-opus-5";
        fixture.request.max_tokens = 1024;
        const nlohmann::json content = ParseBody(fixture.request)["messages"][0]["content"];
        REQUIRE(content.size() == 1);
        CHECK(content[0]["type"] == "text");
    }
}

TEST_CASE("BuildRequestBody: invalid UTF-8 is replaced with U+FFFD, never thrown",
          "[anthropic_request]") {
    // Tool output reaches message text unsanitized; dump()'s default error
    // handler used to throw type_error.316 on a binary tool result, and the
    // provider's build call was outside its try/catch. The escaping now
    // replaces invalid sequences instead of throwing.
    const std::string binary = "bad \xff\xfe bytes";
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{binary}}}});
    fixture.request.system = "sys \xff";
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    nlohmann::json body;
    REQUIRE_NOTHROW(body = ParseBody(fixture.request));

    const std::string replacement = "\xEF\xBF\xBD";  // U+FFFD
    CHECK(body["system"][0]["text"] == "sys " + replacement);
    CHECK(body["messages"][0]["content"][0]["text"] ==
          "bad " + replacement + replacement + " bytes");
}

TEST_CASE("ToAnthropicTools: no function wrapper, matches ToolDefinition directly",
         "[anthropic_request]") {
    llm::ToolDefinition tool;
    tool.name = "read";
    tool.description = "reads a file";
    tool.input_schema = {{"type", "object"}};

    const nlohmann::json out = ToAnthropicTools({tool});
    REQUIRE(out.size() == 1);
    CHECK(out[0]["name"] == "read");
    CHECK(out[0]["description"] == "reads a file");
    CHECK(out[0]["input_schema"]["type"] == "object");
    CHECK_FALSE(out[0].contains("type"));   // no {"type":"function","function":{...}} wrapper
}

TEST_CASE("ToAnthropicToolChoice: kind mapping", "[anthropic_request]") {
    CHECK(ToAnthropicToolChoice({llm::ToolChoiceKind::Auto, std::nullopt})["type"] == "auto");
    CHECK(ToAnthropicToolChoice({llm::ToolChoiceKind::None, std::nullopt})["type"] == "none");
    CHECK(ToAnthropicToolChoice({llm::ToolChoiceKind::Required, std::nullopt})["type"] == "any");

    llm::ToolChoiceSpec specific{llm::ToolChoiceKind::Specific, std::string("read")};
    const auto out = ToAnthropicToolChoice(specific);
    CHECK(out["type"] == "tool");
    CHECK(out["name"] == "read");
}

TEST_CASE("ToAnthropicToolChoice: Specific without a tool_name throws", "[anthropic_request]") {
    llm::ToolChoiceSpec specific{llm::ToolChoiceKind::Specific, std::nullopt};
    CHECK_THROWS_AS(ToAnthropicToolChoice(specific), std::invalid_argument);
}

TEST_CASE("BuildRequestBody: a message whose content is entirely dropped is skipped",
          "[anthropic_request][invariant]") {
    // An assistant turn consisting only of thinking that is not replayed --
    // unsigned, another model's, or with no producer -- would otherwise
    // serialize as "content":[], which the API rejects outright.
    llm::ThinkingBlock dropped = GENERATE(Stamped(SignedThinking("hmm", std::nullopt)),
                                          Stamped(SignedThinking("hmm", std::string("sig")),
                                                  "claude-sonnet-5"),
                                          SignedThinking("hmm", std::string("sig")));
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}},
                     llm::Message{llm::Role::Assistant, {dropped}},
                     llm::Message{llm::Role::User, {llm::TextBlock{"continue"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    REQUIRE(body["messages"].is_array());
    // The empty assistant message vanishes; the two user messages merge.
    REQUIRE(body["messages"].size() == 1);
    CHECK(body["messages"][0]["role"] == "user");
    CHECK(body["messages"][0]["content"].size() == 2);
}

TEST_CASE("BuildRequestBody: a signed thinking-only assistant turn renders as its own message",
          "[anthropic_request]") {
    // Replayable content must NOT be skipped -- dropping it would break the
    // extended-thinking tool loop the signature exists to serve.
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}},
                     llm::Message{llm::Role::Assistant,
                                  {Stamped(SignedThinking("hmm", std::string("sig")))}},
                     llm::Message{llm::Role::User, {llm::TextBlock{"continue"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;

    const nlohmann::json body = ParseBody(fixture.request);
    REQUIRE(body["messages"].size() == 3);
    CHECK(body["messages"][1]["role"] == "assistant");
    REQUIRE(body["messages"][1]["content"].size() == 1);
    CHECK(body["messages"][1]["content"][0]["type"] == "thinking");
    CHECK(body["messages"][1]["content"][0]["signature"] == "sig");
}

TEST_CASE("BuildRequestBody: cache_ttl rejects values the API would refuse",
          "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.system = "sys";
    fixture.request.parameters = {{"cache_ttl", "7d"}};
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false), std::invalid_argument);

    Fixture ok = BaseRequest();
    ok.request.system = "sys";
    ok.request.parameters = {{"cache_ttl", "1h"}};
    CHECK_NOTHROW(BuildRequestBody(ok.request, false));
}

TEST_CASE("BuildRequestBody: a boolean session_id is consumed, never a body field",
          "[anthropic_request][session]") {
    // The session's routing key rides the x-session-id HEADER on this backend;
    // the real API rejects unknown top-level body fields, so neither the
    // explicit true nor the opting-out false may leak through as a bogus one.
    Fixture on = BaseRequest();
    on.request.parameters = {{"session_id", true}};
    CHECK_FALSE(ParseBody(on.request).contains("session_id"));

    Fixture off = BaseRequest();
    off.request.parameters = {{"session_id", false}};
    CHECK_FALSE(ParseBody(off.request).contains("session_id"));
}

TEST_CASE("BuildRequestBody: a string session_id passes through verbatim as a static key",
          "[anthropic_request][session]") {
    // The static form is the user's explicit choice to put a routing key on
    // the body; OpenRouter's body value would take precedence over the header.
    Fixture fixture = BaseRequest();
    fixture.request.session_id = "01ABCDEF";
    fixture.request.parameters = {{"session_id", "my-static-key"}};

    const nlohmann::json body = ParseBody(fixture.request);

    CHECK(body["session_id"] == "my-static-key");
}

TEST_CASE("SessionIdHeaderValue: the parameters contract", "[anthropic_request][session]") {
    llm::ChatRequest absent;
    absent.session_id = "01ABCDEF";
    CHECK(SessionIdHeaderValue(absent) == "01ABCDEF");

    llm::ChatRequest empty;
    CHECK(SessionIdHeaderValue(empty).empty());

    llm::ChatRequest off;
    off.session_id = "01ABCDEF";
    off.parameters = {{"session_id", false}};
    CHECK(SessionIdHeaderValue(off).empty());

    llm::ChatRequest on;
    on.session_id = "01ABCDEF";
    on.parameters = {{"session_id", true}};
    CHECK(SessionIdHeaderValue(on) == "01ABCDEF");

    llm::ChatRequest stat;
    stat.session_id = "01ABCDEF";
    stat.parameters = {{"session_id", "my-static-key"}};
    CHECK(SessionIdHeaderValue(stat).empty());
}

TEST_CASE("BuildRequestBody: a strict tool carries strict:true, others carry no field",
          "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    llm::ToolDefinition strict_tool{"record_summary", "d", nlohmann::json::object()};
    strict_tool.strict = true;
    fixture.request.tools = {{"read", "d", nlohmann::json::object()}, strict_tool};

    const nlohmann::json tools = ParseBody(fixture.request)["tools"];
    REQUIRE(tools.size() == 2);
    CHECK_FALSE(tools[0].contains("strict"));
    CHECK(tools[1]["strict"] == true);
}

TEST_CASE("BuildRequestBody: invalid UTF-8 in any JSON value is replaced, never thrown",
          "[anthropic_request]") {
    // Regression: parameters, tool_use inputs and tool schemas were dumped
    // with the strict handler, so one bad byte failed every later request.
    std::string bad = "a";
    bad += '\xff';
    bad += 'b';
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}},
                     llm::Message{llm::Role::Assistant,
                                  {llm::ToolUseBlock{"t1", "read", nlohmann::json{{"path", bad}}}}},
                     llm::Message{llm::Role::User,
                                  {llm::ToolResultBlock{"t1", {llm::TextBlock{"ok"}}, false}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;
    fixture.request.parameters = {{"metadata", {{"user_id", bad}}}};
    llm::ToolDefinition tool;
    tool.name = "read";
    tool.description = bad;
    tool.input_schema = {{"type", "object"}, {"description", bad}};
    fixture.request.tools = {tool};
    const nlohmann::json body = ParseBody(fixture.request);
    CHECK(body["metadata"]["user_id"] == "a\xEF\xBF\xBD" "b");
    CHECK(body["messages"][1]["content"][0]["input"]["path"] == "a\xEF\xBF\xBD" "b");
    CHECK(body["tools"][0]["input_schema"]["description"] == "a\xEF\xBF\xBD" "b");
}

TEST_CASE("BuildRequestBody: a cache_ttl that is not a string is refused", "[anthropic_request]") {
    Fixture fixture = BaseRequest();
    fixture.request.parameters = {{"cache_ttl", 60}};
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false), std::invalid_argument);
}

TEST_CASE("BuildRequestBody: a request with nothing to send is refused", "[anthropic_request]") {
    // Regression: every message dropped sent "messages":[], an opaque 400.
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{" \n"}}}});
    fixture.request.model = "claude-opus-5";
    fixture.request.max_tokens = 1024;
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false), std::invalid_argument);
}

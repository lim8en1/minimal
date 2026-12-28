#include <catch2/catch_test_macros.hpp>

#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "minimal/llm/provider.hpp"
#include "minimal/ext/provider-openai/dialect.hpp"
#include "openai_request.hpp"

using namespace minimal;
using namespace minimal::provider_openai;

namespace {

// ChatRequest BORROWS its messages (see chat.hpp), so a test that builds one has
// to keep the vector alive alongside it rather than inside it. Pairing the two
// here is what stops every test from having to remember that. Non-copyable on
// purpose: a copy would leave the span pointing at the original's buffer.
struct Fixture {
    std::vector<llm::Message> messages;
    llm::ChatRequest request;

    explicit Fixture(std::vector<llm::Message> m) : messages(std::move(m)) {
        request.messages = messages;
    }
    // Copying would leave the span pointing at the original's buffer, so it is
    // gone. Moving is fine but not free: a moved vector keeps its heap buffer,
    // yet the span has to be re-pointed at the member that now owns it rather
    // than left aliasing a moved-from object.
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    Fixture(Fixture&& other) noexcept
        : messages(std::move(other.messages)), request(std::move(other.request)) {
        request.messages = messages;
    }
};

Fixture BaseRequest() {
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}});
    fixture.request.model = "gpt-4o-mini";
    return fixture;
}

// The builder returns the serialized body (that is the point of it -- no DOM of
// the history); tests parse it to make structural assertions.
nlohmann::json ParseBody(const llm::ChatRequest& request) {
    return nlohmann::json::parse(BuildRequestBody(request, /*stream=*/false));
}

}  // namespace

TEST_CASE("BuildRequestBody: structural fields always win over parameters", "[openai_request]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.parameters = {{"model", "bogus"}, {"temperature", 0.7}, {"stream", true}};
    request.stream = false;

    const nlohmann::json body = ParseBody(request);

    CHECK(body["model"] == "gpt-4o-mini");
    CHECK(body["temperature"] == 0.7);  // untouched pass-through knob survives
    CHECK(body["stream"] == false);     // ChatRequest's own member wins
}

TEST_CASE("BuildRequestBody: colliding parameter keys are dropped, never emitted as duplicates",
          "[openai_request][invariant]") {
    // The old DOM builder let the later structural write overwrite the
    // parameter inside one object. A string builder appends in order, so the
    // guarantee has to come from DROPPING colliding keys -- emitting both would
    // leave precedence to whatever parser the backend uses.
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.parameters = {{"model", "bogus"},
                          {"messages", "bogus"},
                          {"stream", true},
                          {"tools", "bogus"},
                          {"tool_choice", "bogus"},
                          {"max_tokens", 1},
                          {"stream_options", "bogus"},
                          {"temperature", 0.7}};

    const std::string text = BuildRequestBody(request, /*stream=*/false);

    // No duplicate keys: every structural name appears AT MOST once in the
    // serialized body (absence rules themselves are covered by the dedicated
    // tests below).
    for (const std::string_view key : {"model", "messages", "stream", "tools", "tool_choice",
                                       "max_tokens", "stream_options"}) {
        std::size_t occurrences = 0;
        for (std::size_t pos = text.find("\"" + std::string(key) + "\""); pos != std::string::npos;
             pos = text.find("\"" + std::string(key) + "\"", pos + 1)) {
            ++occurrences;
        }
        CHECK(occurrences <= 1);
    }

    const nlohmann::json body = nlohmann::json::parse(text);
    CHECK(body["model"] == "gpt-4o-mini");
    CHECK(body["temperature"] == 0.7);  // the non-structural knob survives
}

TEST_CASE("BuildRequestBody: system prompt is prepended", "[openai_request]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.system = "you are a bot";

    const nlohmann::json messages = ParseBody(request)["messages"];

    REQUIRE(messages.size() == 2);
    CHECK(messages[0]["role"] == "system");
    CHECK(messages[0]["content"] == "you are a bot");
    CHECK(messages[1]["role"] == "user");
    CHECK(messages[1]["content"] == "hi");
}

TEST_CASE("BuildRequestBody: assistant message with one tool call", "[openai_request]") {
    Fixture fixture({llm::Message{llm::Role::Assistant,
                                  {llm::ToolUseBlock{"call_1", "read", {{"path", "a.txt"}}}}}});

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 1);
    CHECK(messages[0]["role"] == "assistant");
    CHECK(messages[0]["content"].is_null());
    REQUIRE(messages[0]["tool_calls"].size() == 1);
    CHECK(messages[0]["tool_calls"][0]["id"] == "call_1");
    CHECK(messages[0]["tool_calls"][0]["function"]["name"] == "read");
    CHECK(messages[0]["tool_calls"][0]["function"]["arguments"] == nlohmann::json({{"path", "a.txt"}}).dump());
}

TEST_CASE("BuildRequestBody: assistant message with multiple tool calls stays one message",
          "[openai_request]") {
    Fixture fixture({llm::Message{
        llm::Role::Assistant,
        {llm::ToolUseBlock{"call_1", "read", nlohmann::json::object()},
         llm::ToolUseBlock{"call_2", "write", nlohmann::json::object()}}}});

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 1);
    REQUIRE(messages[0]["tool_calls"].size() == 2);
    CHECK(messages[0]["tool_calls"][0]["id"] == "call_1");
    CHECK(messages[0]["tool_calls"][1]["id"] == "call_2");
}

TEST_CASE("BuildRequestBody: multi-block user message concatenates into one content string",
          "[openai_request][mention]") {
    // The shape @-mention expansion produces (verbatim text + framed attachment
    // blocks). OpenAI chat-completions content is a plain string, so the blocks
    // concatenate -- harmless because the <file> framing is self-delimiting.
    // This is the re-proof that the flattening at openai_request.cpp's text join
    // is safe for exactly this message shape.
    Fixture fixture({llm::Message{
        llm::Role::User,
        {llm::TextBlock{"see @a.md and @b.md"},
         llm::TextBlock{"<file path=\"a.md\">\nA\n</file>"},
         llm::TextBlock{"<file path=\"b.md\">\nB\n</file>"}}}});

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 1);
    CHECK(messages[0]["role"] == "user");
    CHECK(messages[0]["content"] ==
          "see @a.md and @b.md<file path=\"a.md\">\nA\n</file><file path=\"b.md\">\nB\n</file>");
}

TEST_CASE("BuildRequestBody: N tool results explode into N tool messages", "[openai_request]") {
    llm::ToolResultBlock result1{"call_1", {llm::TextBlock{"result one"}}, false};
    llm::ToolResultBlock result2{"call_2", {llm::TextBlock{"result two"}}, false};
    Fixture fixture({llm::Message{llm::Role::User, {result1, result2}}});

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 2);
    CHECK(messages[0]["role"] == "tool");
    CHECK(messages[0]["tool_call_id"] == "call_1");
    CHECK(messages[0]["content"] == "result one");
    CHECK(messages[1]["role"] == "tool");
    CHECK(messages[1]["tool_call_id"] == "call_2");
    CHECK(messages[1]["content"] == "result two");
}

TEST_CASE("BuildRequestBody: a tool_result's display payload never reaches the model",
          "[openai_request][invariant]") {
    llm::ToolResultBlock result{"call_1", {llm::TextBlock{"ok"}}, false};
    result.display = {{"kind", "diff"}, {"path", "DISPLAY_SENTINEL"}};
    Fixture fixture({llm::Message{llm::Role::User, {result}}});

    const nlohmann::json body = ParseBody(fixture.request);
    CHECK(body.dump().find("DISPLAY_SENTINEL") == std::string::npos);
    CHECK_FALSE(body["messages"][0].contains("display"));
}

TEST_CASE("BuildRequestBody: a whitespace-only tool result serializes as a marker, "
         "never as trimmable-to-empty content", "[openai_request][invariant]") {
    // The executor replaces whitespace-only results before they are persisted,
    // but the store can already hold one from before that guard existed (a
    // command whose whole output was a bare newline). Strict backends trim
    // such content to empty and 400 ("Each message must include content or
    // tool calls" on Databricks via LiteLLM), wedging the session on a row it
    // cannot rewrite -- so the WIRE is the last line of defense.
    llm::ToolResultBlock result{"call_1", {llm::TextBlock{"\n"}}, false};
    Fixture fixture({llm::Message{llm::Role::User, {result}}});

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 1);
    CHECK(messages[0]["role"] == "tool");
    CHECK(messages[0]["content"] == "(no output)");
}

TEST_CASE("BuildRequestBody: whitespace-only text is absent on the wire, never blank content",
          "[openai_request][invariant]") {
    // A persisted model turn that was just "\n" is resent on every later
    // request; strict backends trim it to empty and 400 ("Each message must
    // include content or tool calls"), wedging the session.
    Fixture fixture({
        llm::Message{llm::Role::User, {llm::TextBlock{"go"}}},
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"\n\n"}}},
        llm::Message{llm::Role::Assistant,
                     {llm::TextBlock{" \n"}, llm::ToolUseBlock{"call_1", "read", nlohmann::json::object()}}},
    });

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    // The text-only blank turn is skipped; the one with a tool call keeps the
    // call and carries null content, like any text-less tool-call turn.
    REQUIRE(messages.size() == 2);
    CHECK(messages[0]["role"] == "user");
    CHECK(messages[1]["role"] == "assistant");
    CHECK(messages[1]["content"].is_null());
    CHECK(messages[1]["tool_calls"].size() == 1);
}

TEST_CASE("BuildRequestBody: ThinkingBlock is dropped silently", "[openai_request]") {
    Fixture fixture({llm::Message{
        llm::Role::Assistant,
        {llm::ThinkingBlock{"pondering"}, llm::TextBlock{"answer"}}}});

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 1);
    CHECK(messages[0]["content"] == "answer");
}

TEST_CASE("BuildRequestBody: an assistant message whose only content was a dropped "
         "ThinkingBlock is skipped entirely, not sent as empty content",
         "[openai_request]") {
    // Same rule provider-anthropic's request builder applies for its own
    // equivalent case: {"role":"assistant","content":""} with no tool_calls
    // either is a content-less, tool-call-less turn a strict OpenAI-
    // compatible backend can 400 on. Surrounded by user turns so the fix's
    // effect (the assistant message vanishing, not just its content) is
    // observable in the message COUNT, and to prove the two user turns
    // don't accidentally fold into one in its absence.
    Fixture fixture({
        llm::Message{llm::Role::User, {llm::TextBlock{"question one"}}},
        llm::Message{llm::Role::Assistant, {llm::ThinkingBlock{"pondering"}}},
        llm::Message{llm::Role::User, {llm::TextBlock{"question two"}}},
    });

    const nlohmann::json messages = ParseBody(fixture.request)["messages"];

    REQUIRE(messages.size() == 2);
    CHECK(messages[0]["role"] == "user");
    CHECK(messages[0]["content"] == "question one");
    CHECK(messages[1]["role"] == "user");
    CHECK(messages[1]["content"] == "question two");
}

TEST_CASE("BuildRequestBody: text that needs JSON escaping survives a round-trip",
          "[openai_request]") {
    // Hand-rolled serialization is where escaping bugs live: quotes, backslashes,
    // newlines, and unicode all pass through the string builder now.
    const std::string nasty = "quote \" backslash \\ newline \n tab \t unicode \xe2\x9c\x93";
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{nasty}}}});
    fixture.request.system = "sys \" \\ \n";

    const nlohmann::json body = ParseBody(fixture.request);

    CHECK(body["messages"][0]["content"] == "sys \" \\ \n");  // the system prompt
    CHECK(body["messages"][1]["content"] == nasty);
}

TEST_CASE("BuildRequestBody: invalid UTF-8 is replaced with U+FFFD, never thrown",
          "[openai_request]") {
    // Tool output reaches message text unsanitized; dump()'s default error
    // handler used to throw type_error.316 on a binary tool result, and the
    // provider's build call was outside its try/catch -- one bad byte bricked
    // every subsequent turn. The escaping now replaces invalid sequences.
    const std::string binary = "bad \xff\xfe bytes";
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{binary}}}});
    fixture.request.system = "sys \xff";

    nlohmann::json body;
    REQUIRE_NOTHROW(body = ParseBody(fixture.request));

    const std::string replacement = "\xEF\xBF\xBD";  // U+FFFD
    CHECK(body["messages"][0]["content"] == "sys " + replacement);
    CHECK(body["messages"][1]["content"] ==
          "bad " + replacement + replacement + " bytes");
}

TEST_CASE("ToOpenAiToolChoice: all four kinds", "[openai_request]") {
    CHECK(ToOpenAiToolChoice(llm::ToolChoiceSpec{llm::ToolChoiceKind::Auto, std::nullopt}) == "auto");
    CHECK(ToOpenAiToolChoice(llm::ToolChoiceSpec{llm::ToolChoiceKind::None, std::nullopt}) == "none");
    CHECK(ToOpenAiToolChoice(llm::ToolChoiceSpec{llm::ToolChoiceKind::Required, std::nullopt}) == "required");

    const nlohmann::json specific = ToOpenAiToolChoice(llm::ToolChoiceSpec{llm::ToolChoiceKind::Specific, "read"});
    CHECK(specific["type"] == "function");
    CHECK(specific["function"]["name"] == "read");
}

TEST_CASE("BuildRequestBody: tools/tool_choice omitted when there are no tools", "[openai_request]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.parameters = {{"tools", nlohmann::json::array({1})}, {"tool_choice", "auto"}};

    const nlohmann::json body = ParseBody(request);

    CHECK_FALSE(body.contains("tools"));
    CHECK_FALSE(body.contains("tool_choice"));
}

TEST_CASE("BuildRequestBody: tool order is preserved, never re-sorted", "[openai_request]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.tools = {{"zzz", "d1", nlohmann::json::object()}, {"aaa", "d2", nlohmann::json::object()}};

    const nlohmann::json tools = ParseBody(request)["tools"];

    REQUIRE(tools.size() == 2);
    CHECK(tools[0]["function"]["name"] == "zzz");
    CHECK(tools[1]["function"]["name"] == "aaa");
}

TEST_CASE("BuildRequestBody: stream_options.include_usage set iff streaming", "[openai_request]") {
    // The stream flag is a BuildRequestBody PARAMETER now -- request.stream is
    // ignored -- so this drives the parameter directly on one fixture.
    Fixture fixture = BaseRequest();
    CHECK(nlohmann::json::parse(BuildRequestBody(fixture.request, /*stream=*/true))
              ["stream_options"]["include_usage"] == true);
    CHECK_FALSE(
        nlohmann::json::parse(BuildRequestBody(fixture.request, /*stream=*/false))
            .contains("stream_options"));
}

TEST_CASE("BuildRequestBody: max_tokens presence and precedence over parameters", "[openai_request]") {
    Fixture with_max_fixture = BaseRequest();
    auto& with_max = with_max_fixture.request;
    with_max.max_tokens = 256;
    with_max.parameters = {{"max_tokens", 1}};
    CHECK(ParseBody(with_max)["max_tokens"] == 256);

    Fixture without_max_fixture = BaseRequest();
    auto& without_max = without_max_fixture.request;
    without_max.parameters = {{"max_tokens", 1}};
    CHECK_FALSE(ParseBody(without_max).contains("max_tokens"));
}

TEST_CASE("BuildRequestBody: max_tokens_field renames the output-cap key and drops the "
          "colliding parameter",
          "[openai_request]") {
    // Newer OpenAI models reject the legacy "max_tokens" key in favor of
    // "max_completion_tokens"; the provider entry's max_tokens_field switches
    // the spelling. The ACTIVE cap field is dropped from `parameters` too, so
    // a backend never sees two competing caps; the OTHER spelling passes
    // through untouched (it is the user's parameters, not a structural key).
    Fixture fixture = BaseRequest();
    fixture.request.max_tokens = 256;
    fixture.request.parameters = {{"max_completion_tokens", 1}, {"temperature", 0.5}};

    const auto body = nlohmann::json::parse(
        BuildRequestBody(fixture.request, /*stream=*/false, "max_completion_tokens"));
    CHECK(body["max_completion_tokens"] == 256);   // the structural cap, renamed
    CHECK_FALSE(body.contains("max_tokens"));      // no legacy key either
    CHECK(body["temperature"] == 0.5);             // unrelated parameters survive

    // Default (empty field name) is byte-compatible with the historical form.
    const auto default_body =
        nlohmann::json::parse(BuildRequestBody(fixture.request, /*stream=*/false, ""));
    CHECK(default_body["max_tokens"] == 256);
}

namespace {

// The cache-marker mechanism, apart from any platform's rule for when to use
// it (openai-openrouter's tests own that): marks both places, with `ttl`.
class MarkingDialect final : public Dialect {
public:
    explicit MarkingDialect(std::string ttl = "") : ttl_(std::move(ttl)) {}
    ext::provider_openai::CacheMarkers CacheMarking(const llm::ChatRequest&) const override {
        return {true, true, ttl_};
    }

private:
    std::string ttl_;
};

nlohmann::json ParseBody(const llm::ChatRequest& request, const Dialect& dialect) {
    return nlohmann::json::parse(BuildRequestBody(request, /*stream=*/false, "max_tokens", dialect));
}

// Consumes "steer", writes "route" from the session id.
class RoutingDialect final : public Dialect {
public:
    bool ConsumesParameter(std::string_view key, const nlohmann::json&) const override {
        return key == "steer";
    }
    nlohmann::json ExtraBodyFields(const llm::ChatRequest& request) const override {
        return {{"route", request.session_id}};
    }
};

}  // namespace

TEST_CASE("BuildRequestBody: the generic dialect sends the plain protocol, no platform extras",
          "[openai_request][dialect]") {
    // No markers, no session routing, nothing consumed: a platform's keys in
    // `parameters` are ordinary body fields to a plain backend.
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.system = "you are a bot";
    request.session_id = "01ABCDEF";
    request.parameters = {{"cache_control", true}, {"temperature", 0.5}};

    const nlohmann::json body = ParseBody(request);

    REQUIRE(body["messages"].size() == 2);
    CHECK(body["messages"][0]["content"].is_string());
    CHECK(body["messages"][1]["content"].is_string());
    CHECK_FALSE(body.contains("session_id"));
    CHECK(body["cache_control"] == true);
    CHECK(body["temperature"] == 0.5);
}

TEST_CASE("BuildRequestBody: a dialect's consumed parameters and own fields, never duplicated",
          "[openai_request][dialect][invariant]") {
    RoutingDialect dialect;
    Fixture fixture = BaseRequest();
    fixture.request.session_id = "01ABCDEF";
    fixture.request.max_tokens = 64;
    fixture.request.parameters = {{"steer", true}, {"route", "from-parameters"}, {"top_p", 1}};

    const std::string text = BuildRequestBody(fixture.request, /*stream=*/true, "max_tokens", dialect);
    const nlohmann::json body = nlohmann::json::parse(text);

    CHECK_FALSE(body.contains("steer"));
    CHECK(body["route"] == "01ABCDEF");  // the dialect's value; the parameter is dropped
    CHECK(body["top_p"] == 1);
    std::size_t occurrences = 0;
    for (std::size_t pos = text.find("\"route\""); pos != std::string::npos;
         pos = text.find("\"route\"", pos + 1)) {
        ++occurrences;
    }
    CHECK(occurrences == 1);
    // After the cap, before stream_options: a byte-stable position.
    CHECK(text.find("\"max_tokens\"") < text.find("\"route\""));
    CHECK(text.find("\"route\"") < text.find("\"stream_options\""));
}

TEST_CASE("BuildRequestBody: a dialect's own fields never repeat the request's members",
          "[openai_request][dialect][invariant]") {
    // A plugin's fields, held to the builder's no-duplicate-key guarantee:
    // the structural members and the active cap are the request's.
    class Clobbering final : public Dialect {
    public:
        nlohmann::json ExtraBodyFields(const llm::ChatRequest&) const override {
            return {{"model", "other"}, {"max_completion_tokens", 1}, {"messages", nullptr},
                    {"stream_options", nullptr}, {"route", "r"}};
        }
    };
    Fixture fixture = BaseRequest();
    fixture.request.max_tokens = 64;
    const std::string text =
        BuildRequestBody(fixture.request, /*stream=*/true, "max_completion_tokens", Clobbering());
    for (const char* key : {R"("model":)", R"("max_completion_tokens":)", R"("messages":)",
                            R"("stream_options":)"}) {
        CAPTURE(key);
        CHECK(text.find(key) == text.rfind(key));
    }
    const nlohmann::json body = nlohmann::json::parse(text);
    CHECK(body["model"] != "other");
    CHECK(body["max_completion_tokens"] == 64);
    CHECK(body["route"] == "r");

    // Nor do they sample in parallel: only choices[0] is read, whoever asks.
    class Parallel final : public Dialect {
    public:
        nlohmann::json ExtraBodyFields(const llm::ChatRequest&) const override { return {{"n", 5}}; }
    };
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false, "max_tokens", Parallel()), llm::LlmError);
}

TEST_CASE("BuildRequestBody: cache markers on the system block and the conversation tail",
          "[openai_request][cache]") {
    // The Anthropic-style form: system as a marked part array (tools render
    // before system, so one marker caches both) plus a breakpoint on the LAST
    // wire message -- the growing tail. Everything before the tail stays a
    // plain string so the cached prefix is byte-stable.
    Fixture fixture({
        llm::Message{llm::Role::User, {llm::TextBlock{"first turn"}}},
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"earlier answer"}}},
        llm::Message{llm::Role::User, {llm::TextBlock{"the tail"}}},
    });
    auto& request = fixture.request;
    request.system = "you are a bot";

    const nlohmann::json messages = ParseBody(request, MarkingDialect())["messages"];

    REQUIRE(messages.size() == 4);
    CHECK(messages[0]["content"][0]["cache_control"] == nlohmann::json({{"type", "ephemeral"}}));
    CHECK(messages[0]["content"][0]["text"] == "you are a bot");
    CHECK(messages[1]["content"].is_string());
    CHECK(messages[2]["content"].is_string());
    CHECK(messages[3]["content"][0]["cache_control"]["type"] == "ephemeral");
    CHECK(messages[3]["content"][0]["text"] == "the tail");
}

TEST_CASE("BuildRequestBody: the tail marker lands on the last EXPLODED wire message",
          "[openai_request][cache]") {
    // One llm::Message of tool results becomes N wire messages; the breakpoint
    // goes on the final one, not the llm::Message boundary.
    llm::ToolResultBlock result1{"call_1", {llm::TextBlock{"result one"}}, false};
    llm::ToolResultBlock result2{"call_2", {llm::TextBlock{"result two"}}, false};
    Fixture fixture({llm::Message{llm::Role::User, {result1, result2}}});

    const nlohmann::json messages = ParseBody(fixture.request, MarkingDialect())["messages"];

    REQUIRE(messages.size() == 2);
    CHECK(messages[0]["content"].is_string());
    CHECK_FALSE(messages[0].contains("cache_control"));
    CHECK(messages[1]["content"][0]["cache_control"]["type"] == "ephemeral");
    CHECK(messages[1]["content"][0]["text"] == "result two");
}

TEST_CASE("BuildRequestBody: the tail marker skips a content-less assistant tail",
          "[openai_request][cache]") {
    // An assistant tool_call message has no text part to hang the breakpoint
    // on -- content stays null and the system marker still covers the prefix.
    Fixture fixture({
        llm::Message{llm::Role::User, {llm::TextBlock{"run it"}}},
        llm::Message{llm::Role::Assistant,
                     {llm::ToolUseBlock{"call_1", "read", {{"path", "a.txt"}}}}},
    });
    auto& request = fixture.request;
    request.system = "sys";

    const nlohmann::json messages = ParseBody(request, MarkingDialect())["messages"];

    REQUIRE(messages.size() == 3);
    CHECK(messages[2]["content"].is_null());
    CHECK(messages[2]["tool_calls"].size() == 1);
    CHECK(messages[0]["content"][0]["cache_control"]["type"] == "ephemeral");
}

TEST_CASE("BuildRequestBody: a marker ttl rides every breakpoint", "[openai_request][cache]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    request.system = "sys";

    const nlohmann::json body = ParseBody(request, MarkingDialect("1h"));

    CHECK(body["messages"][0]["content"][0]["cache_control"]["ttl"] == "1h");
    CHECK(body["messages"][1]["content"][0]["cache_control"]["ttl"] == "1h");
}

TEST_CASE("BuildRequestBody: a strict tool carries function.strict:true", "[openai_request]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    llm::ToolDefinition strict_tool{"record_summary", "d", nlohmann::json::object()};
    strict_tool.strict = true;
    request.tools = {{"read", "d", nlohmann::json::object()}, strict_tool};

    const nlohmann::json tools = ParseBody(request)["tools"];
    REQUIRE(tools.size() == 2);
    CHECK_FALSE(tools[0]["function"].contains("strict"));
    CHECK(tools[1]["function"]["strict"] == true);
}

TEST_CASE("BuildRequestBody: parallel sampling n > 1 is refused; n == 1 and odd n pass through",
          "[openai_request]") {
    // Only choices[0] is read: n > 1 would generate and bill choices that are
    // silently dropped.
    Fixture fixture = BaseRequest();
    fixture.request.parameters = {{"n", 2}};
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false), llm::LlmError);
    fixture.request.parameters = {{"n", 1.5}};
    CHECK_THROWS_AS(BuildRequestBody(fixture.request, false), llm::LlmError);

    fixture.request.parameters = {{"n", 1}};
    CHECK(ParseBody(fixture.request)["n"] == 1);
    fixture.request.parameters = {{"n", "3"}};  // not a number: the backend's to judge
    CHECK(ParseBody(fixture.request)["n"] == "3");
}

TEST_CASE("BuildRequestBody: a request with nothing to send fails naming why",
          "[openai_request]") {
    // "messages": [] is a generic 400 from every OpenAI-compatible server.
    Fixture blank({llm::Message{llm::Role::User, {llm::TextBlock{" \n"}}}});
    blank.request.model = "m";
    CHECK_THROWS_AS(BuildRequestBody(blank.request, false), std::invalid_argument);
    // A system prompt alone is something to send.
    blank.request.system = "sys";
    CHECK(ParseBody(blank.request)["messages"].size() == 1);
}

TEST_CASE("BuildRequestBody: invalid UTF-8 in parameters, tool arguments and schemas is replaced",
          "[openai_request][invariant]") {
    // Every dump in the builder, not only message text: one bad byte in a
    // parameter value, a replayed call's input or a tool's schema threw
    // type_error.316 and failed every turn as a RequestError.
    const std::string bad = "x\xff";
    Fixture fixture({llm::Message{llm::Role::User, {llm::TextBlock{"go"}}},
                     llm::Message{llm::Role::Assistant,
                                  {llm::ToolUseBlock{"call_1", "read", nlohmann::json{{"path", bad}}}}},
                     llm::Message{llm::Role::User, {llm::ToolResultBlock{"call_1", {llm::TextBlock{"ok"}}}}}});
    fixture.request.model = "m";
    fixture.request.parameters = {{"stop", bad}};
    fixture.request.tools.push_back(
        llm::ToolDefinition{"read", "reads", nlohmann::json{{"description", bad}}});

    nlohmann::json body;
    REQUIRE_NOTHROW(body = ParseBody(fixture.request));
    const std::string replaced = "x\xEF\xBF\xBD";
    CHECK(body["stop"] == replaced);
    CHECK(body["tools"][0]["function"]["parameters"]["description"] == replaced);
    CHECK(nlohmann::json::parse(body["messages"][1]["tool_calls"][0]["function"]["arguments"]
                                    .get<std::string>())["path"] == replaced);
}

// --- response_schema: the reply's form --------------------------------------

TEST_CASE("BuildRequestBody: a response schema is sent as response_format json_schema",
          "[openai_request][response_schema]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    const nlohmann::json schema = {{"type", "object"},
                                   {"properties", {{"total", {{"type", "number"}}}}},
                                   {"required", {"total"}},
                                   {"additionalProperties", false}};
    request.response_schema = llm::ResponseSchema{"result", schema, true};
    // An operator's own response_format yields to the request's.
    request.parameters = {{"response_format", {{"type", "json_object"}}}, {"temperature", 0.1}};
    request.tools.push_back(llm::ToolDefinition{"report_failure", "d", {{"type", "object"}}, false});

    const std::string text = BuildRequestBody(request, /*stream=*/false);
    const nlohmann::json body = nlohmann::json::parse(text);
    CHECK(body.at("response_format") ==
          nlohmann::json{{"type", "json_schema"},
                         {"json_schema", {{"name", "result"}, {"schema", schema}, {"strict", true}}}});
    // Beside the tools: OpenAI takes the pair.
    CHECK(body.at("tools").size() == 1);
    CHECK(body.at("temperature") == 0.1);
    // Once: the parameters' copy is dropped, not sent beside it.
    CHECK(text.find("\"response_format\"") == text.rfind("\"response_format\""));

    request.response_schema->strict = false;
    CHECK(ParseBody(request).at("response_format").at("json_schema").at("strict") == false);
}

TEST_CASE("BuildRequestBody: without a response schema the parameters' response_format passes",
          "[openai_request][response_schema]") {
    Fixture fixture = BaseRequest();
    fixture.request.parameters = {{"response_format", {{"type", "json_object"}}}};
    CHECK(ParseBody(fixture.request).at("response_format") ==
          nlohmann::json{{"type", "json_object"}});
}

namespace {

// A dialect that writes its own response_format body field.
class FormatWritingDialect final : public ext::provider_openai::Dialect {
public:
    nlohmann::json ExtraBodyFields(const llm::ChatRequest&) const override {
        return {{"response_format", {{"type", "json_object"}}}, {"x_platform", 1}};
    }
};

}  // namespace

TEST_CASE("BuildRequestBody: a dialect's own response_format yields to the request's schema",
          "[openai_request][response_schema]") {
    Fixture fixture = BaseRequest();
    auto& request = fixture.request;
    const FormatWritingDialect dialect;
    request.response_schema = llm::ResponseSchema{"result", {{"type", "object"}}, false};

    for (const bool stream : {false, true}) {
        const std::string text = BuildRequestBody(request, stream, "max_tokens", dialect);
        const nlohmann::json body = nlohmann::json::parse(text);
        CHECK(body.at("response_format").at("type") == "json_schema");
        CHECK(body.at("x_platform") == 1);
        CHECK(text.find("\"response_format\"") == text.rfind("\"response_format\""));
    }
    // Without a schema the dialect's field stands.
    request.response_schema.reset();
    CHECK(nlohmann::json::parse(BuildRequestBody(request, false, "max_tokens", dialect))
              .at("response_format") == nlohmann::json{{"type", "json_object"}});
}

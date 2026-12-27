// provider-openai's reasoning replay: what it captures (stamped with the
// model that wrote it), and what it sends back -- to that model only, in the
// dialect's field, unless the entry turned it off.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "loopback_http_server.hpp"
#include "openai-openrouter/openrouter_dialect.hpp"
#include "openai_provider.hpp"
#include "openai_request.hpp"
#include "openai_response.hpp"
#include "openai_stream_reassembler.hpp"

using namespace minimal;
using namespace minimal::provider_openai;
using Catch::Matchers::ContainsSubstring;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

constexpr const char* kModel = "glm-5.3";

llm::ThinkingBlock Thought(std::string text, std::string producer,
                           std::optional<std::string> data = std::nullopt) {
    llm::ThinkingBlock block{std::move(text), std::nullopt};
    block.producer = std::move(producer);
    block.provider_data = std::move(data);
    return block;
}

// One tool round, the shape interleaved-thinking models need their
// reasoning back in.
struct Conversation {
    std::vector<llm::Message> messages;
    llm::ChatRequest request;

    explicit Conversation(llm::ThinkingBlock thought) {
        messages = {
            llm::Message{llm::Role::User, {llm::TextBlock{"read a.txt"}}},
            llm::Message{llm::Role::Assistant,
                         {std::move(thought), llm::TextBlock{"reading"},
                          llm::ToolUseBlock{"call_1", "read", {{"path", "a.txt"}}}}},
            llm::Message{llm::Role::User,
                         {llm::ToolResultBlock{"call_1", {llm::TextBlock{"hello"}}}}},
        };
        request.messages = messages;
        request.model = kModel;
    }
    Conversation(const Conversation&) = delete;
    Conversation& operator=(const Conversation&) = delete;
};

nlohmann::json Assistant(const llm::ChatRequest& request, const Dialect& dialect = GenericDialect(),
                         bool replay = true) {
    const auto body =
        nlohmann::json::parse(BuildRequestBody(request, false, "max_tokens", dialect, replay));
    for (const auto& message : body.at("messages")) {
        if (message.at("role") == "assistant") return message;
    }
    FAIL("no assistant message");
    return {};
}

}  // namespace

// --- replay -------------------------------------------------------------------------

TEST_CASE("reasoning goes back to the model that wrote it, under reasoning_content",
          "[openai_reasoning]") {
    Conversation same(Thought("BANANA42 look first", kModel));
    const nlohmann::json message = Assistant(same.request);
    CHECK(message.at("reasoning_content") == "BANANA42 look first");
    CHECK(message.at("content") == "reading");
    CHECK(message.at("tool_calls").size() == 1);
}

TEST_CASE("reasoning another model wrote, or nobody, is not sent", "[openai_reasoning]") {
    // A mid-session model switch: the old model's thinking is not the new one's.
    Conversation other(Thought("theirs", "some-other-model"));
    CHECK_FALSE(Assistant(other.request).contains("reasoning_content"));
    // No producer: stored before it was stamped, or edited by a stream guard.
    Conversation legacy(Thought("unknown", ""));
    CHECK_FALSE(Assistant(legacy.request).contains("reasoning_content"));
    // Empty text and no data: nothing to send.
    Conversation empty(Thought("", kModel));
    CHECK_FALSE(Assistant(empty.request).contains("reasoning_content"));
}

TEST_CASE("options.reasoning_replay false sends none", "[openai_reasoning]") {
    Conversation same(Thought("mine", kModel));
    CHECK_FALSE(Assistant(same.request, GenericDialect(), /*replay=*/false)
                    .contains("reasoning_content"));
}

TEST_CASE("several thinking stretches go back joined; a thinking-only turn is still skipped",
          "[openai_reasoning]") {
    std::vector<llm::Message> messages = {
        llm::Message{llm::Role::User, {llm::TextBlock{"q"}}},
        llm::Message{llm::Role::Assistant,
                     {Thought("first", kModel), llm::TextBlock{"middle"}, Thought("second", kModel)}},
        llm::Message{llm::Role::User, {llm::TextBlock{"q2"}}},
        llm::Message{llm::Role::Assistant, {Thought("alone", kModel)}},
        llm::Message{llm::Role::User, {llm::TextBlock{"q3"}}},
    };
    llm::ChatRequest request;
    request.messages = messages;
    request.model = kModel;
    const auto body = nlohmann::json::parse(BuildRequestBody(request, false));
    const auto& wire = body.at("messages");
    REQUIRE(wire.size() == 4);  // the thinking-only turn has nothing to hang it on
    CHECK(wire[1].at("reasoning_content") == "first\n\nsecond");
    CHECK(wire[1].at("content") == "middle");
}

TEST_CASE("a user message's thinking is never replayed", "[openai_reasoning][invariant]") {
    std::vector<llm::Message> messages = {
        llm::Message{llm::Role::User, {Thought("odd", kModel), llm::TextBlock{"q"}}}};
    llm::ChatRequest request;
    request.messages = messages;
    request.model = kModel;
    CHECK(BuildRequestBody(request, false).find("odd") == std::string::npos);
}

// --- capture -------------------------------------------------------------------------

TEST_CASE("captured reasoning is stamped with the request's model", "[openai_reasoning]") {
    const auto body = nlohmann::json::parse(R"({"id": "c", "model": "served-name",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning_content": "hmm", "content": "ok"}}]})");
    const auto parsed = ParseNonStreamingResponse(body, GenericDialect(), kModel);
    const auto& thinking = std::get<llm::ThinkingBlock>(parsed.content[0]);
    // The request's wire name, which is what the next request carries -- not
    // the name the server reports back.
    CHECK(thinking.producer == kModel);
    CHECK_FALSE(thinking.provider_data.has_value());

    OpenAiStreamReassembler reassembler(GenericDialect(), kModel);
    const llm::StreamEventSink sink = [](const llm::StreamEvent&) { return true; };
    REQUIRE(reassembler.FeedFrame(
        R"({"id":"c","model":"served-name","choices":[{"delta":{"reasoning_content":"a"}}]})", sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{},"finish_reason":"stop"}]})", sink));
    CHECK(std::get<llm::ThinkingBlock>(reassembler.Finalize().content[0]).producer == kModel);
}

TEST_CASE("with no dialect, reasoning read as `reasoning` goes back as reasoning_content",
          "[openai_reasoning]") {
    // Ollama, Groq and LM Studio spell it `reasoning`; reading it is
    // tolerance, not a dialect -- what goes back is the plain protocol's.
    const auto body = nlohmann::json::parse(R"({"id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning": "BANANA42", "content": "reading",
            "tool_calls": [{"id": "call_1", "type": "function",
                "function": {"name": "read", "arguments": "{}"}}]}}]})");
    const auto parsed = ParseNonStreamingResponse(body, GenericDialect(), kModel);
    REQUIRE(parsed.content.size() == 3);
    Conversation same(std::get<llm::ThinkingBlock>(parsed.content[0]));
    const nlohmann::json message = Assistant(same.request);
    CHECK(message.at("reasoning_content") == "BANANA42");
    CHECK_FALSE(message.contains("reasoning"));
}

TEST_CASE("OpenAiProvider's captured reasoning is what the next request sends back",
          "[openai_reasoning]") {
    // Turn one captures reasoning through the real provider; turn two, the
    // same model, carries it.
    LoopbackHttpServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"id":"c","model":"x","choices":[{"message":{"role":"assistant",)"
        R"("reasoning_content":"BANANA42","content":"one"},"finish_reason":"stop"}]})")});
    llm::ProviderConfig config;
    config.base_url = server.url("/v1");
    OpenAiProvider provider(config);

    std::vector<llm::Message> history{llm::Message{llm::Role::User, {llm::TextBlock{"q1"}}}};
    llm::ChatRequest first;
    first.model = kModel;
    first.messages = history;
    const llm::ChatResponse reply = provider.Complete(first);
    REQUIRE(reply.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(reply.content[0]).producer == kModel);

    history.push_back(llm::Message{llm::Role::Assistant, reply.content});
    history.push_back(llm::Message{llm::Role::User, {llm::TextBlock{"q2"}}});
    llm::ChatRequest second;
    second.model = kModel;
    second.messages = history;
    CHECK(Assistant(second).at("reasoning_content") == "BANANA42");
    // Compaction keeps a retained turn's reasoning: the plain protocol does
    // not tie thinking to the prefix it was produced against.
    CHECK_FALSE(provider.BindsThinkingToPrefix());
}

// --- the openrouter dialect's reasoning_details -----------------------------------------

TEST_CASE("openrouter: reasoning and reasoning_details go back to their model",
          "[openai_reasoning][openai_openrouter]") {
    const openai_openrouter::OpenRouterDialect dialect;
    Conversation same(Thought("text", kModel,
                              R"([{"type":"reasoning.text","text":"text","signature":"s","index":0}])"));
    const nlohmann::json message = Assistant(same.request, dialect);
    CHECK(message.at("reasoning") == "text");
    CHECK_FALSE(message.contains("reasoning_content"));
    CHECK(message.at("reasoning_details") ==
          nlohmann::json::parse(R"([{"type":"reasoning.text","text":"text","signature":"s","index":0}])"));

    // Encrypted only (an OpenAI model behind OpenRouter): no text, the
    // details alone.
    Conversation encrypted(
        Thought("", kModel, R"([{"type":"reasoning.encrypted","data":"blob","index":0}])"));
    const nlohmann::json sealed = Assistant(encrypted.request, dialect);
    CHECK_FALSE(sealed.contains("reasoning"));
    CHECK(sealed.at("reasoning_details")[0].at("data") == "blob");

    // A damaged stored row is skipped, never a request that cannot be built.
    Conversation damaged(Thought("t", kModel, "not json"));
    const nlohmann::json kept = Assistant(damaged.request, dialect);
    CHECK(kept.at("reasoning") == "t");
    CHECK_FALSE(kept.contains("reasoning_details"));
    // So is one nested past the parser's depth bound: it is never parsed.
    const std::string deep = std::string(100000, '[') + std::string(100000, ']');
    Conversation nested(Thought("d", kModel, deep));
    const nlohmann::json bounded = Assistant(nested.request, dialect);
    CHECK(bounded.at("reasoning") == "d");
    CHECK_FALSE(bounded.contains("reasoning_details"));
}

TEST_CASE("openrouter: streamed reasoning_details fold into one array per thinking stretch",
          "[openai_reasoning][openai_openrouter]") {
    const openai_openrouter::OpenRouterDialect dialect;
    OpenAiStreamReassembler reassembler(dialect, kModel);
    const llm::StreamEventSink sink = [](const llm::StreamEvent&) { return true; };
    REQUIRE(reassembler.FeedFrame(
        R"({"id":"c","model":"m","choices":[{"delta":{"reasoning":"Let ",)"
        R"("reasoning_details":[{"type":"reasoning.text","text":"Let ","index":0,"format":"x"}]}}]})",
        sink));
    REQUIRE(reassembler.FeedFrame(
        R"({"choices":[{"delta":{"reasoning":"me",)"
        R"("reasoning_details":[{"type":"reasoning.text","text":"me","index":0}]}}]})",
        sink));
    REQUIRE(reassembler.FeedFrame(
        R"({"choices":[{"delta":{"reasoning_details":[{"type":"reasoning.text","text":"",)"
        R"("signature":"sig","index":0}]}}]})",
        sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]})",
                                  sink));
    const llm::ChatResponse response = reassembler.Finalize();
    REQUIRE(response.content.size() == 2);
    const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
    CHECK(thinking.text == "Let me");
    CHECK(thinking.producer == kModel);
    REQUIRE(thinking.provider_data.has_value());
    CHECK(nlohmann::json::parse(*thinking.provider_data) ==
          nlohmann::json::parse(
              R"([{"type":"reasoning.text","text":"Let me","index":0,"format":"x","signature":"sig"}])"));
}

TEST_CASE("openrouter: reasoning sent only as encrypted details still becomes a block",
          "[openai_reasoning][openai_openrouter]") {
    const openai_openrouter::OpenRouterDialect dialect;
    OpenAiStreamReassembler reassembler(dialect, kModel);
    std::vector<llm::StreamEvent> events;
    const llm::StreamEventSink sink = [&](const llm::StreamEvent& event) {
        events.push_back(event);
        return true;
    };
    REQUIRE(reassembler.FeedFrame(
        R"({"id":"c","model":"m","choices":[{"delta":{"reasoning_details":)"
        R"([{"type":"reasoning.encrypted","data":"blob","index":0}]}}]})",
        sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]})",
                                  sink));
    const llm::ChatResponse response = reassembler.Finalize();
    REQUIRE(response.content.size() == 2);
    const auto& thinking = std::get<llm::ThinkingBlock>(response.content[0]);
    CHECK(thinking.text.empty());
    REQUIRE(thinking.provider_data.has_value());
    CHECK(nlohmann::json::parse(*thinking.provider_data)[0].at("data") == "blob");
    // No thinking was shown: no thinking delta streamed for it.
    for (const auto& event : events) CHECK_FALSE(std::holds_alternative<llm::ThinkingDeltaEvent>(event));

    // Non-streamed, the same.
    const auto body = nlohmann::json::parse(R"({"id":"c","model":"m","choices":[{"finish_reason":"stop",
        "message":{"role":"assistant","content":"ok",
                   "reasoning_details":[{"type":"reasoning.encrypted","data":"blob"}]}}]})");
    const auto parsed = ParseNonStreamingResponse(body, dialect, kModel);
    REQUIRE(parsed.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(parsed.content[0]).provider_data.has_value());
}

TEST_CASE("openrouter: encrypted details after streamed text land after it, not ahead",
          "[openai_reasoning][openai_openrouter]") {
    // The sink saw the text as block 0; the details' own block must not take
    // that place in the response.
    const openai_openrouter::OpenRouterDialect dialect;
    OpenAiStreamReassembler reassembler(dialect, kModel);
    std::vector<llm::StreamEvent> events;
    const llm::StreamEventSink sink = [&](const llm::StreamEvent& event) {
        events.push_back(event);
        return true;
    };
    REQUIRE(reassembler.FeedFrame(R"({"id":"c","model":"m","choices":[{"delta":{"content":"ok"}}]})",
                                  sink));
    REQUIRE(reassembler.FeedFrame(
        R"({"choices":[{"delta":{"reasoning_details":)"
        R"([{"type":"reasoning.encrypted","data":"blob","index":0}]},"finish_reason":"stop"}]})",
        sink));
    const llm::ChatResponse response = reassembler.Finalize();
    REQUIRE(response.content.size() == 2);
    REQUIRE(std::holds_alternative<llm::TextBlock>(response.content[0]));
    CHECK(std::get<llm::TextBlock>(response.content[0]).text == "ok");
    REQUIRE(std::holds_alternative<llm::ThinkingBlock>(response.content[1]));
    const auto& thinking = std::get<llm::ThinkingBlock>(response.content[1]);
    REQUIRE(thinking.provider_data.has_value());
    CHECK(nlohmann::json::parse(*thinking.provider_data)[0].at("data") == "blob");
    for (const auto& event : events) {
        if (const auto* text = std::get_if<llm::TextDeltaEvent>(&event)) CHECK(text->block_index == 0);
    }
}

TEST_CASE("openrouter: MergeReasoningDetails joins a detail's parts, keeps distinct ones",
          "[openai_reasoning][openai_openrouter]") {
    CHECK_FALSE(openai_openrouter::MergeReasoningDetails({}).has_value());
    CHECK_FALSE(openai_openrouter::MergeReasoningDetails({nlohmann::json::array(), "x"}).has_value());
    const auto merged = openai_openrouter::MergeReasoningDetails({
        nlohmann::json::parse(R"([{"type":"reasoning.summary","summary":"a","index":0}])"),
        nlohmann::json::parse(R"([{"type":"reasoning.summary","summary":"b","index":0},
                                  {"type":"reasoning.encrypted","data":"d","index":1}])"),
    });
    REQUIRE(merged.has_value());
    CHECK(nlohmann::json::parse(*merged) == nlohmann::json::parse(
                                                R"([{"type":"reasoning.summary","summary":"ab","index":0},
                                                    {"type":"reasoning.encrypted","data":"d","index":1}])"));
}

TEST_CASE("a dialect's replay never names a member the message is built from",
          "[openai_reasoning][dialect][invariant]") {
    // A plugin's answer, held to the builder's no-duplicate-key guarantee:
    // its text under "content" and extras under "role"/"tool_calls" would
    // otherwise put those keys in the message twice.
    class Clobbering final : public Dialect {
    public:
        ext::provider_openai::ReasoningReplay ReasoningOut(
            const std::vector<const llm::ThinkingBlock*>&) const override {
            ext::provider_openai::ReasoningReplay replay;
            replay.field = "content";
            replay.extra = {{"role", "system"}, {"tool_calls", nlohmann::json::array()},
                            {"kept", true}};
            return replay;
        }
    };
    Conversation conversation(Thought("t", kModel));
    const std::string text =
        BuildRequestBody(conversation.request, false, "max_tokens", Clobbering(), true);
    const auto count = [&](const std::string& needle) {
        std::size_t n = 0;
        for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
        return n;
    };
    CHECK(count(R"("role":)") == 3);        // one per wire message
    CHECK(count(R"("tool_calls":)") == 1);  // the assistant's own
    const nlohmann::json message = Assistant(conversation.request, Clobbering());
    CHECK(message.at("role") == "assistant");
    CHECK(message.at("content") == "reading");
    CHECK(message.at("kept") == true);

    // An empty member name is no member, for the text or an extra.
    class Nameless final : public Dialect {
    public:
        ext::provider_openai::ReasoningReplay ReasoningOut(
            const std::vector<const llm::ThinkingBlock*>&) const override {
            ext::provider_openai::ReasoningReplay replay;
            replay.field = "";
            replay.extra = {{"", "x"}, {"kept", true}};
            return replay;
        }
    };
    const std::string nameless =
        BuildRequestBody(conversation.request, false, "max_tokens", Nameless(), true);
    CHECK(nameless.find(R"("":)") == std::string::npos);
    CHECK(Assistant(conversation.request, Nameless()).at("kept") == true);

    // An extra repeating the text's own (free) member: the text wins, once.
    class Repeating final : public Dialect {
    public:
        ext::provider_openai::ReasoningReplay ReasoningOut(
            const std::vector<const llm::ThinkingBlock*>&) const override {
            ext::provider_openai::ReasoningReplay replay;
            replay.field = "reasoning";
            replay.extra = {{"reasoning", "dup"}, {"kept", true}};
            return replay;
        }
    };
    const std::string repeated =
        BuildRequestBody(conversation.request, false, "max_tokens", Repeating(), true);
    CHECK(repeated.find(R"("reasoning":)") == repeated.rfind(R"("reasoning":)"));
    CHECK(Assistant(conversation.request, Repeating()).at("reasoning") == "t");
}

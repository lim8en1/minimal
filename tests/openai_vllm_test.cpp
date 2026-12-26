// openai-vllm: vLLM's dialect of provider-openai, through the host's real
// parsers, error classifier and catalog.

#include <catch2/catch_test_macros.hpp>

#include <string>

#include <nlohmann/json.hpp>

#include "openai-vllm/vllm_dialect.hpp"
#include "openai_error_mapping.hpp"
#include "openai_model_catalog.hpp"
#include "openai_response.hpp"
#include "openai_stream_reassembler.hpp"

using namespace minimal;
using minimal::openai_vllm::VllmDialect;

namespace {
const VllmDialect kDialect;
}  // namespace

TEST_CASE("vllm: the catalog reads max_model_len, never a guess", "[openai_vllm]") {
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "Qwen/Qwen3-32B", "max_model_len": 40960, "object": "model"},
        {"id": "zero", "max_model_len": 0},
        {"id": "frac", "max_model_len": 4096.5},
        {"id": "text", "max_model_len": "big"},
        {"id": "bare"}
    ]})", kDialect);
    REQUIRE(models.size() == 5);
    CHECK(models[0].context_window_tokens == 40960);
    for (std::size_t i = 1; i < models.size(); ++i) {
        CAPTURE(models[i].id);
        CHECK_FALSE(models[i].context_window_tokens.has_value());
    }
}

TEST_CASE("vllm: reasoning under either name", "[openai_vllm]") {
    for (const char* key : {"reasoning_content", "reasoning"}) {
        CAPTURE(key);
        nlohmann::json body = nlohmann::json::parse(R"({"id": "c", "model": "m",
            "choices": [{"finish_reason": "stop", "message": {"role": "assistant", "content": "ok"}}]})");
        body["choices"][0]["message"][key] = "thought";
        const auto response = provider_openai::ParseNonStreamingResponse(body, kDialect);
        REQUIRE(response.content.size() == 2);
        CHECK(std::get<llm::ThinkingBlock>(response.content[0]).text == "thought");
    }

    provider_openai::OpenAiStreamReassembler reassembler(kDialect);
    const llm::StreamEventSink sink = [](const llm::StreamEvent&) { return true; };
    REQUIRE(reassembler.FeedFrame(
        R"({"id":"c","model":"m","choices":[{"delta":{"reasoning":"a","reasoning_content":null}}]})",
        sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{"reasoning_content":"b"}}]})", sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{},"finish_reason":"stop"}]})", sink));
    const auto streamed = reassembler.Finalize();
    REQUIRE(streamed.content.size() == 1);
    CHECK(std::get<llm::ThinkingBlock>(streamed.content[0]).text == "ab");
}

TEST_CASE("vllm: exception-class types, a numeric code and detail", "[openai_vllm][errors]") {
    using Category = llm::LlmErrorCategory;
    // The older flat shape: message, type and a numeric code at the top.
    const llm::LlmError flat = provider_openai::ClassifyErrorEventData(
        R"({"object":"error","message":"too long","type":"BadRequestError","code":400})", kDialect);
    CHECK(flat.category() == Category::RequestError);
    CHECK(std::string(flat.what()) == "too long");
    CHECK(provider_openai::ClassifyErrorEventData(R"({"error":{"type":"InternalServerError"}})",
                                                  kDialect)
              .category() == Category::ServerError);
    // A numeric code alone is the status it stands for.
    CHECK(provider_openai::ClassifyErrorEventData(R"({"error":{"message":"busy","code":429}})",
                                                  kDialect)
              .category() == Category::RateLimit);
    CHECK(provider_openai::ClassifyErrorEventData(R"({"error":{"message":"bad","code":400}})",
                                                  kDialect)
              .category() == Category::RequestError);
    // FastAPI's detail, when there is no message.
    CHECK(std::string(
              provider_openai::ClassifyHttpFailure(404, R"({"detail":"Not Found"})", {}, kDialect)
                  .what()) == "Not Found");
}

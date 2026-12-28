// openai-deepseek: DeepSeek's dialect of provider-openai, through the host's
// real usage parser.

#include <catch2/catch_test_macros.hpp>

#include <string>

#include <nlohmann/json.hpp>

#include "openai-deepseek/deepseek_dialect.hpp"
#include "openai_response.hpp"

using namespace minimal;
using minimal::openai_deepseek::DeepSeekDialect;

TEST_CASE("deepseek: flat cache hits are the cached prompt tokens", "[openai_deepseek]") {
    const DeepSeekDialect dialect;
    const auto usage = provider_openai::ParseUsage(
        nlohmann::json::parse(R"({"prompt_tokens": 100, "completion_tokens": 5,
            "prompt_cache_hit_tokens": 30, "prompt_cache_miss_tokens": 70})"),
        dialect);
    CHECK(usage.cache_read_input_tokens == 30);
    CHECK(usage.input_tokens == 70);  // misses only

    // OpenAI's nested count wins when both shapes are present.
    const auto both = provider_openai::ParseUsage(
        nlohmann::json::parse(R"({"prompt_tokens": 100, "completion_tokens": 5,
            "prompt_cache_hit_tokens": 30, "prompt_tokens_details": {"cached_tokens": 40}})"),
        dialect);
    CHECK(both.cache_read_input_tokens == 40);
    CHECK(both.input_tokens == 60);

    // A nested count of 0 is still the nested count.
    const auto nested_zero = provider_openai::ParseUsage(
        nlohmann::json::parse(R"({"prompt_tokens": 100, "prompt_cache_hit_tokens": 30,
            "prompt_tokens_details": {"cached_tokens": 0}})"),
        dialect);
    CHECK(nested_zero.cache_read_input_tokens == 0);
    CHECK(nested_zero.input_tokens == 100);

    // Hits beyond the prompt are clamped to it: never more cache reads than
    // prompt, and none without a prompt count.
    const auto over = provider_openai::ParseUsage(
        nlohmann::json::parse(R"({"prompt_tokens": 100, "prompt_cache_hit_tokens": 130})"), dialect);
    CHECK(over.cache_read_input_tokens == 100);
    CHECK(over.input_tokens == 0);
    const auto no_prompt = provider_openai::ParseUsage(
        nlohmann::json::parse(R"({"prompt_cache_hit_tokens": 30})"), dialect);
    CHECK(no_prompt.cache_read_input_tokens == 0);

    // A hostile count is no count.
    for (const char* hits : {"-5", "12.5", "\"30\""}) {
        CAPTURE(hits);
        const auto odd = provider_openai::ParseUsage(
            nlohmann::json::parse(std::string(R"({"prompt_tokens": 100, "prompt_cache_hit_tokens": )") +
                                  hits + "}"),
            dialect);
        CHECK(odd.cache_read_input_tokens == 0);
        CHECK(odd.input_tokens == 100);
    }
}

TEST_CASE("deepseek: no structured outputs, so a preset that needs them refuses the entry",
          "[openai_deepseek][response_schema]") {
    // json_object only: there is no schema DeepSeek would enforce.
    CHECK(DeepSeekDialect{}.StructuredOutputs() == minimal::llm::ResponseSchemaSupport::kNone);
}

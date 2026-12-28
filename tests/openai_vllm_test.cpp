// openai-vllm: vLLM's dialect of provider-openai, through the host's real
// catalog. Its errors are the host's (openai_error_mapping_test.cpp).

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "openai-vllm/vllm_dialect.hpp"
#include "openai_model_catalog.hpp"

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

TEST_CASE("vllm: structured outputs only on a request with no callable tool",
          "[openai_vllm][response_schema]") {
    CHECK(kDialect.StructuredOutputs() == minimal::llm::ResponseSchemaSupport::kWithoutTools);
}

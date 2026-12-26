// openai-llamacpp: llama.cpp's dialect of provider-openai, through the host's
// real catalog. Its errors are the host's (openai_error_mapping_test.cpp).

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "openai-llamacpp/llamacpp_dialect.hpp"
#include "openai_model_catalog.hpp"

using namespace minimal;
using minimal::openai_llamacpp::LlamaCppDialect;

namespace {
const LlamaCppDialect kDialect;
}  // namespace

TEST_CASE("llamacpp: the catalog reads meta.n_ctx_train, never a guess", "[openai_llamacpp]") {
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "qwen2.5-coder-32b-instruct",
         "meta": {"n_ctx_train": 32768, "n_params": 32760256128}},
        {"id": "zero", "meta": {"n_ctx_train": 0}},
        {"id": "frac", "meta": {"n_ctx_train": 32768.5}},
        {"id": "flat", "n_ctx_train": 32768},
        {"id": "odd-meta", "meta": "x"}
    ]})", kDialect);
    REQUIRE(models.size() == 5);
    CHECK(models[0].context_window_tokens == 32768);
    CHECK(models[0].metadata.at("meta").at("n_params") == 32760256128);
    for (std::size_t i = 1; i < models.size(); ++i) {
        CAPTURE(models[i].id);
        CHECK_FALSE(models[i].context_window_tokens.has_value());
    }
}

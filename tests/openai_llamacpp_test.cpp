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

TEST_CASE("llamacpp: a router's context_length is the window, loaded or not",
          "[openai_llamacpp]") {
    // Rows as a router-mode llama-server lists them. The loaded model was
    // started with --ctx-size 8192 and trained on 131072: the window is what
    // the server allocated, not what the model could take. An unloaded model
    // has no meta at all. A batch model (--ctx-size 524288 --parallel 4)
    // reports its per-slot share.
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "llama-1b", "aliases": ["llama-1b"], "tags": [], "object": "model",
         "owned_by": "llamacpp", "created": 1798397670,
         "status": {"value": "loaded",
                    "args": ["llama-server", "--ctx-size", "8192", "--parallel", "1"]},
         "architecture": {"input_modalities": ["text"], "output_modalities": ["text"]},
         "source": "preset", "can_remove": false,
         "context_length": 8192,
         "meta": {"vocab_type": 2, "n_vocab": 128256, "n_ctx": 8192, "n_ctx_train": 131072,
                  "n_embd": 2048, "n_params": 1235814432, "size": 1183228032,
                  "ftype": "Q6_K"}},
        {"id": "ornith-1.5-9b", "object": "model", "owned_by": "llamacpp",
         "status": {"value": "unloaded",
                    "args": ["llama-server", "--ctx-size", "262144", "--parallel", "1"]},
         "context_length": 262144},
        {"id": "m-batch", "owned_by": "llamacpp", "status": {"value": "unloaded"},
         "context_length": 131072},
        {"id": "two-slots", "context_length": 4096,
         "meta": {"n_ctx": 8192, "n_ctx_train": 131072}},
        {"id": "odd-meta", "context_length": 16384, "meta": "x"}
    ]})", kDialect);
    REQUIRE(models.size() == 5);
    CHECK(models[0].context_window_tokens == 8192);
    CHECK(models[1].context_window_tokens == 262144);
    CHECK(models[2].context_window_tokens == 131072);
    // The per-slot share wins over the loaded total, and a meta the dialect
    // cannot read takes nothing from it.
    CHECK(models[3].context_window_tokens == 4096);
    CHECK(models[4].context_window_tokens == 16384);
}

TEST_CASE("llamacpp: without context_length, meta.n_ctx, then meta.n_ctx_train",
          "[openai_llamacpp]") {
    // A single-model llama-server lists only meta: the loaded context wins
    // over the trained one, which answers only when it is all there is. A
    // context_length or n_ctx that is no positive integer is skipped, not
    // taken.
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "single", "meta": {"n_ctx": 16384, "n_ctx_train": 131072}},
        {"id": "trained-only", "meta": {"n_ctx_train": 32768}},
        {"id": "bad-length", "context_length": 0, "meta": {"n_ctx": 4096}},
        {"id": "frac-length", "context_length": 8192.5, "meta": {"n_ctx_train": 65536}},
        {"id": "text-length", "context_length": "8192", "meta": {"n_ctx": -1, "n_ctx_train": 2048}}
    ]})", kDialect);
    REQUIRE(models.size() == 5);
    CHECK(models[0].context_window_tokens == 16384);
    CHECK(models[1].context_window_tokens == 32768);
    CHECK(models[2].context_window_tokens == 4096);
    CHECK(models[3].context_window_tokens == 65536);
    CHECK(models[4].context_window_tokens == 2048);
}

TEST_CASE("llamacpp: no positive integer anywhere is no window, never a guess",
          "[openai_llamacpp]") {
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "qwen2.5-coder-32b-instruct",
         "meta": {"n_ctx_train": 32768, "n_params": 32760256128}},
        {"id": "zero", "context_length": 0, "meta": {"n_ctx": 0, "n_ctx_train": 0}},
        {"id": "frac", "meta": {"n_ctx": 4096.5, "n_ctx_train": 32768.5}},
        {"id": "float", "context_length": 8192.0, "meta": {"n_ctx_train": 8192.0}},
        {"id": "negative", "context_length": -8192},
        {"id": "flat", "n_ctx_train": 32768, "n_ctx": 8192},
        {"id": "odd-meta", "meta": "x"},
        {"id": "bare"}
    ]})", kDialect);
    REQUIRE(models.size() == 8);
    CHECK(models[0].context_window_tokens == 32768);
    CHECK(models[0].metadata.at("meta").at("n_params") == 32760256128);
    for (std::size_t i = 1; i < models.size(); ++i) {
        CAPTURE(models[i].id);
        CHECK_FALSE(models[i].context_window_tokens.has_value());
    }
}

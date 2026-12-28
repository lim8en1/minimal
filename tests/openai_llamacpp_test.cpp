// openai-llamacpp: llama.cpp's dialect of provider-openai, through the host's
// real catalog. Its errors are the host's (openai_error_mapping_test.cpp).

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai-llamacpp/llamacpp_dialect.hpp"
#include "openai_model_catalog.hpp"
#include "openai_options.hpp"
#include "openai_variant_params.hpp"

using namespace minimal;
using minimal::openai_llamacpp::LlamaCppDialect;

namespace {
const LlamaCppDialect kDialect;

using Efforts = std::vector<std::string>;

// A router row whose command line is `args` (the listing's status.args).
nlohmann::json RouterRow(const std::vector<std::string>& args) {
    nlohmann::json command = nlohmann::json::array({"/usr/local/bin/llama-server"});
    for (const auto& arg : args) command.push_back(arg);
    return {{"id", "alias"}, {"status", {{"value", "unloaded"}, {"args", command}}}};
}

std::string ArtifactOf(const std::vector<std::string>& args) {
    return kDialect.Artifact(RouterRow(args));
}

struct Loaded {
    LlamaCppDialect dialect;
    plugins::ServiceRegistry services;
    Loaded() {
        services.Provide("provider-openai.dialect.llamacpp", &dialect);
        services.Seal();
    }
};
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

// --- the weights, the operator's reasoning settings, the rungs ---------------

TEST_CASE("llamacpp: a router row's model file names its artifact", "[openai_llamacpp][metadata]") {
    // As a router lists them (a real row's shape: localhost:8321, Dec 2026).
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "llama-1b", "aliases": ["llama-1b"], "object": "model", "owned_by": "llamacpp",
         "status": {"value": "unloaded",
                    "args": ["/usr/local/bin/llama-server", "--jinja", "--alias", "llama-1b",
                             "--ctx-size", "8192", "--model",
                             "/usr/local/var/llama/models/Llama-3.2-1B-Instruct-UD-Q6_K_XL.gguf",
                             "--n-gpu-layers", "99"]},
         "context_length": 8192}
    ]})", kDialect);
    REQUIRE(models.size() == 1);
    CHECK(models[0].artifact == "Llama-3.2-1B-Instruct-UD-Q6_K_XL");

    // The directory, the extension and a shard label off; the last --model
    // wins, as on llama.cpp's command line; -m too.
    CHECK(ArtifactOf({"-m", "/m/Qwen3-30B-A3B-Q4_K_M-00001-of-00002.gguf"}) == "Qwen3-30B-A3B-Q4_K_M");
    CHECK(ArtifactOf({"--model", "/m/a.gguf", "--model", "C:\\models\\Qwen3-8B.GGUF"}) == "Qwen3-8B");
    CHECK(ArtifactOf({"-m", "/m/name-of-00002"}) == "name-of-00002");
    // A --hf-repo download: the repository, without llama.cpp's quant tag.
    CHECK(ArtifactOf({"-hf", "unsloth/Qwen3.5-4B-GGUF:Q4_K_M"}) == "unsloth/Qwen3.5-4B-GGUF");
    CHECK(ArtifactOf({"--hf-repo", "ggml-org/gpt-oss-20b-GGUF"}) == "ggml-org/gpt-oss-20b-GGUF");
    // The local file names the exact weights: it wins over the repository.
    CHECK(ArtifactOf({"-hf", "unsloth/Qwen3.5-4B-GGUF", "-m", "/c/Qwen3.5-4B-IQ4_XS.gguf"}) ==
          "Qwen3.5-4B-IQ4_XS");
    // Nothing that names weights: no artifact.
    CHECK(ArtifactOf({"--ctx-size", "8192"}).empty());
    CHECK(ArtifactOf({"--model"}).empty());
    CHECK(kDialect.Artifact(nlohmann::json{{"status", {{"args", "x"}}}}).empty());

    // A single-model server lists the file as its id when it has no alias;
    // an alias names nothing.
    CHECK(kDialect.Artifact(nlohmann::json{{"id", "/models/gpt-oss-20b-mxfp4.gguf"}}) ==
          "gpt-oss-20b-mxfp4");
    CHECK(kDialect.Artifact(nlohmann::json{{"id", "qwen3.5-4b"}}).empty());
    CHECK(kDialect.Artifact(nlohmann::json::array()).empty());
}

TEST_CASE("llamacpp: the operator's reasoning settings outrank any catalog's ladder",
          "[openai_llamacpp][metadata][variants]") {
    const auto ladder = [](const std::vector<std::string>& args) {
        return kDialect.EffortLadder(RouterRow(args));
    };
    // Settled on the command line: no rungs, which stands.
    CHECK(ladder({"--reasoning", "off"}) == Efforts{});
    CHECK(ladder({"-rea", "false"}) == Efforts{});
    CHECK(ladder({"--reasoning-effort", "high"}) == Efforts{});
    // The older spelling, as the user's own router lists a model (Dec 2026).
    CHECK(ladder({"--chat-template-kwargs", R"({"enable_thinking":false})"}) == Efforts{});
    CHECK(ladder({"--chat-template-kwargs", R"({"reasoning_effort":"low"})"}) == Efforts{});
    // The last one wins.
    CHECK(ladder({"--reasoning", "off", "--reasoning", "auto"}) == std::nullopt);

    // Left to the template: says nothing, a catalog's ladder applies.
    CHECK(ladder({"--reasoning", "auto"}) == std::nullopt);
    CHECK(ladder({"--reasoning", "on"}) == std::nullopt);
    CHECK(ladder({"--reasoning-effort", "default"}) == std::nullopt);
    CHECK(ladder({"--chat-template-kwargs", R"({"enable_thinking":true})"}) == std::nullopt);
    CHECK(ladder({"--chat-template-kwargs", "{not json"}) == std::nullopt);
    CHECK(ladder({"--jinja"}) == std::nullopt);
    CHECK(kDialect.EffortLadder(nlohmann::json{{"id", "single"}}) == std::nullopt);
}

TEST_CASE("llamacpp: every rung goes verbatim, and none turns thinking off for the template",
          "[openai_llamacpp][variants]") {
    // Through the host's variant params, as a model's sibling is built.
    Loaded loaded;
    const provider_openai::OpenAiVariantParams params(&loaded.services);
    const nlohmann::json metadata = nlohmann::json::object();
    llm::ProviderConfig connection;
    connection.dialect = "llamacpp";
    CHECK(params.DeriveParameters("none", std::nullopt, metadata, connection)->first ==
          nlohmann::json::parse(
              R"({"reasoning_effort": "none", "chat_template_kwargs": {"enable_thinking": false}})"));
    // No generic folding: @max is not a copy of @high.
    for (const char* word : {"minimal", "low", "medium", "high", "xhigh", "max"}) {
        CAPTURE(word);
        CHECK(params.DeriveParameters(word, std::nullopt, metadata, connection)->first ==
              nlohmann::json{{"reasoning_effort", word}});
    }
    // An entry without the dialect keeps the generic mapping: a stamp in
    // the metadata does not spell @none the llama.cpp way.
    CHECK_FALSE(params.DeriveParameters("none", std::nullopt,
                                        {{"provider-openai.dialect", "llamacpp"}}, {}));
}

TEST_CASE("llamacpp: a static model's rungs and one taken on trust are the dialect's too",
          "[openai_llamacpp][variants]") {
    // Neither has a listing to say anything: the entry's dialect spells
    // their rungs, so @none is thinking off there too, not the generic
    // fold's "minimal". A static model's metadata is stamped with it at
    // parse, so the dialect also reads its ladder from what it declares.
    Loaded loaded;
    const provider_openai::OpenAiVariantParams params(&loaded.services);
    config::ProviderConfigExtensions extensions;
    extensions.AddTranslator(
        std::make_shared<provider_openai::OpenAiEntryValidator>(&loaded.services));
    const config::VariantParamsHook hook =
        [&params](const std::string&, const std::string& word, std::optional<int> cap,
                  const nlohmann::json& metadata, const llm::ProviderConfig& connection) {
            return params.DeriveParameters(word, cap, metadata, connection);
        };
    auto config = config::ParseProvidersConfig(nlohmann::json::parse(R"({"providers": {
        "local": {"backend": "openai", "url": "http://localhost:8080/v1", "dialect": "llamacpp",
                  "models": {"qwen": {"variants": ["none", "max"]},
                             "own": {"metadata": {"note": "kept"}}}},
        "router": {"backend": "openai", "url": "http://localhost:8082/v1", "dialect": "llamacpp",
                   "discover": true},
        "plain": {"backend": "openai", "url": "http://localhost:8081/v1",
                  "models": {"qwen": {"variants": ["none"]}}}
    }})"), hook, &extensions);
    config.SetVariantParamsHook(hook);
    int fetches = 0;
    config.SetDiscoveryHook([&fetches](const std::string&, const llm::ProviderConfig&) {
        ++fetches;
        return config::DiscoveryOutcome{};
    });

    const auto none = config.Resolve(config::ModelRef{"local", "qwen@none"});
    REQUIRE(none != nullptr);
    CHECK(none->parameters.at("chat_template_kwargs") ==
          nlohmann::json{{"enable_thinking", false}});
    const auto max = config.Resolve(config::ModelRef{"local", "qwen@max"});
    REQUIRE(max != nullptr);
    CHECK(max->parameters.at("reasoning_effort") == "max");
    const auto own = config.Resolve(config::ModelRef{"local", "own"});
    REQUIRE(own != nullptr);
    CHECK(own->declared_metadata.at("note") == "kept");
    CHECK(own->declared_metadata.at("provider-openai.dialect") == "llamacpp");
    // Before any listing: taken on trust, spelled by the entry's dialect.
    const auto trusted = config.ResolveCached(config::ModelRef{"router", "qwen3-8b@none"});
    REQUIRE(trusted != nullptr);
    CHECK(trusted->provisional);
    CHECK(trusted->parameters.at("chat_template_kwargs") ==
          nlohmann::json{{"enable_thinking", false}});
    CHECK(trusted->parameters.at("reasoning_effort") == "none");
    CHECK(fetches == 0);
    // Without a dialect: the generic mapping.
    const auto plain = config.Resolve(config::ModelRef{"plain", "qwen@none"});
    REQUIRE(plain != nullptr);
    CHECK_FALSE(plain->parameters.contains("chat_template_kwargs"));
    CHECK(plain->parameters.at("reasoning_effort") == "minimal");
    CHECK_FALSE(plain->declared_metadata.contains("provider-openai.dialect"));
}

TEST_CASE("llamacpp: binding the template away or turning Jinja off is no ladder",
          "[openai_llamacpp][metadata][variants]") {
    const auto ladder = [](const std::vector<std::string>& args) {
        return kDialect.EffortLadder(RouterRow(args));
    };
    // The model's own template is not what renders: what a catalog read from
    // the upstream's says nothing about this one.
    CHECK(ladder({"--chat-template", "chatml"}) == Efforts{});
    CHECK(ladder({"--chat-template-file", "/t/custom.jinja"}) == Efforts{});
    // Nor does a server that does not run templates as Jinja read the kwargs.
    CHECK(ladder({"--no-jinja"}) == Efforts{});
    CHECK(ladder({"--no-jinja", "--jinja"}) == std::nullopt);
}

TEST_CASE("llamacpp: structured outputs only on a request with no callable tool",
          "[openai_llamacpp][response_schema]") {
    // llama-server: "Cannot use response_format or json_schema with tools"
    // unless tool_choice is "none".
    CHECK(kDialect.StructuredOutputs() == minimal::llm::ResponseSchemaSupport::kWithoutTools);
}

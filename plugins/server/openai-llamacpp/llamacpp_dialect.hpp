#pragma once

// llama.cpp's llama-server behind provider-openai: what it reports beyond the
// plain protocol.
//
//   catalog  /models rows carry the window a request may use as
//            context_length (a router's, per slot), else meta.n_ctx (the
//            loaded context), else meta.n_ctx_train (the trained one).
//   weights  a router's row lists the command line each model runs with
//            (status.args): its --model file names the weights, else its
//            --hf-repo. That name is the model's artifact (Artifact), the
//            hint a metadata catalog finds the upstream model by -- the id
//            is whatever alias the operator chose. A single-model server's
//            id is the model file itself when it has no alias.
//   ladder   the operator's reasoning settings on that command line
//            (--reasoning off, --reasoning-effort <level>, or the same through
//            --chat-template-kwargs) are the model's, and a template of their
//            own (--chat-template[-file]) or none run as Jinja (--no-jinja)
//            makes what a catalog read upstream moot: it advertises no ladder
//            (EffortLadder: empty, which stands over any catalog's). Without
//            them the row says nothing about reasoning (nullopt).
//   rungs    the chat template reads the effort: every rung goes verbatim as
//            reasoning_effort, and "none" turns thinking off as llama.cpp
//            spells it for the template, chat_template_kwargs.enable_thinking
//            false (EffortParameters) -- for every model of the entry,
//            listed, declared or taken on trust (provider-openai reads the
//            entry's dialect, not the listing's).
//   form     response_format's schema becomes a grammar, but only on a
//            request with no callable tool (StructuredOutputs).
//
// Its errors need no dialect: exceed_context_size_error and the numeric code
// are read by the host on every entry.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_llamacpp {

inline constexpr std::string_view kDialectName = "llamacpp";

class LlamaCppDialect final : public ext::provider_openai::Dialect {
public:
    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override;
    std::string Artifact(const nlohmann::json& row) const override;
    std::optional<std::vector<std::string>> EffortLadder(
        const nlohmann::json& metadata) const override;
    std::optional<nlohmann::json> EffortParameters(const std::string& word,
                                                   const nlohmann::json& metadata) const override;
    // llama-server compiles response_format's schema into a grammar, but
    // refuses it beside tools unless tool_choice is "none" ("Cannot use
    // response_format or json_schema with tools").
    llm::ResponseSchemaSupport StructuredOutputs() const override {
        return llm::ResponseSchemaSupport::kWithoutTools;
    }
};

}  // namespace minimal::openai_llamacpp

#pragma once

// DeepSeek's API behind provider-openai: what it reports beyond the plain
// protocol.
//
//   usage  cached prompt tokens as a flat prompt_cache_hit_tokens, where
//          OpenAI nests them under prompt_tokens_details.cached_tokens.
//   form   no json_schema response_format (json_object only), so no
//          structured outputs.

#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_deepseek {

inline constexpr std::string_view kDialectName = "deepseek";

class DeepSeekDialect final : public ext::provider_openai::Dialect {
public:
    void ReadUsageExtras(const nlohmann::json& usage_json, llm::Usage& usage) const override;
    // DeepSeek's response_format is json_object only: no schema to enforce.
    llm::ResponseSchemaSupport StructuredOutputs() const override {
        return llm::ResponseSchemaSupport::kNone;
    }
};

}  // namespace minimal::openai_deepseek

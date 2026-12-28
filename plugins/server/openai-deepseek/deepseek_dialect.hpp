#pragma once

// DeepSeek's API behind provider-openai: what it reports beyond the plain
// protocol.
//
//   usage  cached prompt tokens as a flat prompt_cache_hit_tokens, where
//          OpenAI nests them under prompt_tokens_details.cached_tokens.

#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_deepseek {

inline constexpr std::string_view kDialectName = "deepseek";

class DeepSeekDialect final : public ext::provider_openai::Dialect {
public:
    void ReadUsageExtras(const nlohmann::json& usage_json, llm::Usage& usage) const override;
};

}  // namespace minimal::openai_deepseek

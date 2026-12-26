#include "deepseek_dialect.hpp"

#include <algorithm>
#include <cstdint>

namespace minimal::openai_deepseek {

void DeepSeekDialect::ReadUsageExtras(const nlohmann::json& usage_json, llm::Usage& usage) const {
    // Same quantity as OpenAI's nested count, which wins when it is sent at
    // all -- a nested 0 is a count of none, not an absent one.
    if (const auto details = usage_json.find("prompt_tokens_details");
        details != usage_json.end() && details->is_object() && details->contains("cached_tokens")) {
        return;
    }
    const auto it = usage_json.find("prompt_cache_hit_tokens");
    // Integers only: a fractional count silently truncating into a
    // valid-looking number is a misparse, not a hit count.
    if (it == usage_json.end() || !it->is_number_integer()) return;
    const std::int64_t hits = it->get<std::int64_t>();
    if (hits <= 0) return;
    // Hits are part of the prompt: never more than it.
    usage.cache_read_input_tokens =
        static_cast<int>(std::min<std::int64_t>(hits, usage.input_tokens));
}

}  // namespace minimal::openai_deepseek

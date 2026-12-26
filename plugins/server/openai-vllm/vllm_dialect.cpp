#include "vllm_dialect.hpp"

namespace minimal::openai_vllm {

using nlohmann::json;

std::optional<std::int64_t> VllmDialect::ContextWindow(const json& row) const {
    // Positive integers only: a fractional or non-positive window is a
    // misparse, and compaction against it would fire every turn.
    const auto it = row.find("max_model_len");
    if (it == row.end() || !it->is_number_integer()) return std::nullopt;
    const std::int64_t value = it->get<std::int64_t>();
    if (value <= 0) return std::nullopt;
    return value;
}

}  // namespace minimal::openai_vllm

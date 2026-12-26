#include "llamacpp_dialect.hpp"

namespace minimal::openai_llamacpp {

using nlohmann::json;

std::optional<std::int64_t> LlamaCppDialect::ContextWindow(const json& row) const {
    // Positive integers only: a fractional or non-positive window is a
    // misparse, and compaction against it would fire every turn.
    const auto meta = row.find("meta");
    if (meta == row.end() || !meta->is_object()) return std::nullopt;
    const auto it = meta->find("n_ctx_train");
    if (it == meta->end() || !it->is_number_integer()) return std::nullopt;
    const std::int64_t value = it->get<std::int64_t>();
    if (value <= 0) return std::nullopt;
    return value;
}

}  // namespace minimal::openai_llamacpp

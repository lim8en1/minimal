#include "llamacpp_dialect.hpp"

#include <initializer_list>

namespace minimal::openai_llamacpp {

using nlohmann::json;

namespace {

// Positive integers only: a fractional or non-positive window is a misparse,
// and compaction against it would fire every turn. Such a value is skipped,
// so the next source answers.
std::optional<std::int64_t> PositiveInteger(const json& object, const char* key) {
    if (!object.is_object()) return std::nullopt;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return std::nullopt;
    const std::int64_t value = it->get<std::int64_t>();
    if (value <= 0) return std::nullopt;
    return value;
}

}  // namespace

std::optional<std::int64_t> LlamaCppDialect::ContextWindow(const json& row) const {
    // What one request may use, most specific first. A router lists
    // context_length for every model, loaded or not, from its --ctx-size and
    // already divided among its --parallel slots. A loaded model's meta.n_ctx
    // is the context it was started with (a single-model server lists only
    // meta). meta.n_ctx_train is what the model was trained on, often far
    // more than the server allocated: the last resort, never ahead of the
    // others, or compaction fires too late and requests overflow.
    if (const auto window = PositiveInteger(row, "context_length")) return window;
    const auto meta = row.find("meta");
    if (meta == row.end()) return std::nullopt;
    for (const char* key : {"n_ctx", "n_ctx_train"}) {
        if (const auto window = PositiveInteger(*meta, key)) return window;
    }
    return std::nullopt;
}

}  // namespace minimal::openai_llamacpp

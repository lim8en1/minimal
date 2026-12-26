#include "vllm_dialect.hpp"

#include <limits>
#include <utility>

namespace minimal::openai_vllm {

using nlohmann::json;
using ext::provider_openai::ErrorKind;

std::optional<ext::provider_openai::ReasoningPiece> VllmDialect::ReadReasoning(
    const json& message_or_delta) const {
    // `reasoning_content` first, the spelling every version sent; then
    // `reasoning`, the newer servers' name for the same text. Never both.
    // Replayed as reasoning_content, the name chat templates read.
    for (const char* key : {"reasoning_content", "reasoning"}) {
        const auto it = message_or_delta.find(key);
        if (it != message_or_delta.end() && it->is_string()) {
            return ext::provider_openai::ReasoningPiece{it->get<std::string>(), nullptr};
        }
    }
    return std::nullopt;
}

void VllmDialect::EnrichError(const json& error, ext::provider_openai::ErrorFacts& facts) const {
    // The status the failure would have had, as error.code: in band it is
    // the only status there is (429 and 5xx retry, a 400 does not).
    if (const auto code = error.find("code"); code != error.end() && code->is_number_integer()) {
        const std::int64_t value = code->get<std::int64_t>();
        if (value > 0 && value <= std::numeric_limits<int>::max()) facts.status = static_cast<int>(value);
    }
    // The server's FastAPI layer answers {"detail": "..."} for a route or
    // validation failure.
    if (facts.message.empty()) {
        if (const auto detail = error.find("detail"); detail != error.end() && detail->is_string()) {
            facts.message = detail->get<std::string>();
        }
    }
}

std::optional<ErrorKind> VllmDialect::ClassifyErrorToken(std::string_view lowered) const {
    // vLLM names the exception class as error.type.
    if (lowered == "badrequesterror") return ErrorKind::Request;
    if (lowered == "internalservererror") return ErrorKind::Server;
    return std::nullopt;
}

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

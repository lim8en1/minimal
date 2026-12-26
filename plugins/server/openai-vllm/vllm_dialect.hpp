#pragma once

// vLLM's OpenAI-compatible server behind provider-openai: what it reports
// beyond the plain protocol.
//
//   catalog    /models rows carry the served window as max_model_len.
//   reasoning  newer servers spell it `reasoning`; older ones
//              `reasoning_content`, the plain protocol's.
//   errors     exception-class types (BadRequestError,
//              InternalServerError), a numeric code standing for the HTTP
//              status, and FastAPI's {"detail": ...}.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_vllm {

inline constexpr std::string_view kDialectName = "vllm";

class VllmDialect final : public ext::provider_openai::Dialect {
public:
    std::optional<ext::provider_openai::ReasoningPiece> ReadReasoning(
        const nlohmann::json& message_or_delta) const override;

    void EnrichError(const nlohmann::json& error,
                     ext::provider_openai::ErrorFacts& facts) const override;
    std::optional<ext::provider_openai::ErrorKind> ClassifyErrorToken(
        std::string_view lowered) const override;

    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override;
};

}  // namespace minimal::openai_vllm

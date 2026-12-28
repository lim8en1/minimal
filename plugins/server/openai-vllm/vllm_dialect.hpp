#pragma once

// vLLM's OpenAI-compatible server behind provider-openai: what it reports
// beyond the plain protocol.
//
//   catalog    /models rows carry the served window as max_model_len.
//
// Its errors need no dialect: the exception-class types, the numeric code
// and FastAPI's {"detail": ...} are read by the host on every entry.

#include <cstdint>
#include <optional>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_vllm {

inline constexpr std::string_view kDialectName = "vllm";

class VllmDialect final : public ext::provider_openai::Dialect {
public:
    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override;
};

}  // namespace minimal::openai_vllm

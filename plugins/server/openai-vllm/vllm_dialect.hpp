#pragma once

// vLLM's OpenAI-compatible server behind provider-openai: what it reports
// beyond the plain protocol.
//
//   catalog    /models rows carry the served window as max_model_len.
//   form       response_format's schema, only on a request with no callable
//              tool (StructuredOutputs).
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
    // vLLM decodes the whole reply under response_format's schema, which
    // leaves a tool parser no call syntax to find: only without tools.
    llm::ResponseSchemaSupport StructuredOutputs() const override {
        return llm::ResponseSchemaSupport::kWithoutTools;
    }
};

}  // namespace minimal::openai_vllm

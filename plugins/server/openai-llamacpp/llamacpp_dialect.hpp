#pragma once

// llama.cpp's llama-server behind provider-openai: what it reports beyond the
// plain protocol.
//
//   catalog  /models rows carry the window a request may use as
//            context_length (a router's, per slot), else meta.n_ctx (the
//            loaded context), else meta.n_ctx_train (the trained one).
//
// Its errors need no dialect: exceed_context_size_error and the numeric code
// are read by the host on every entry.

#include <cstdint>
#include <optional>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_llamacpp {

inline constexpr std::string_view kDialectName = "llamacpp";

class LlamaCppDialect final : public ext::provider_openai::Dialect {
public:
    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override;
};

}  // namespace minimal::openai_llamacpp

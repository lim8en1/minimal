#pragma once

#include <nlohmann/json.hpp>

#include "minimal/llm/provider.hpp"
#include "minimal/net/http_client.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// Holds only its ProviderConfig, its dialect and a stateless HttpClient value
// -- no mutable state survives a call, per LlmProvider's thread-safety
// contract; instances are shared across concurrent sessions by the provider
// instance cache (ProviderInstanceCache). The dialect is a plugin's object,
// alive as long as the process (plugins are never unloaded).
class OpenAiProvider : public llm::LlmProvider {
public:
    explicit OpenAiProvider(llm::ProviderConfig config, const Dialect& dialect = GenericDialect())
        : config_(std::move(config)), dialect_(&dialect) {}

    llm::ChatResponse Complete(const llm::ChatRequest& request) override;
    llm::ChatResponse StreamComplete(const llm::ChatRequest& request, const llm::StreamEventSink& sink) override;
    // The platform's: the protocol has response_format, but not every server
    // behind it honours it, or beside tools (Dialect::StructuredOutputs).
    llm::ResponseSchemaSupport response_schema_support() const override {
        return dialect_->StructuredOutputs();
    }

private:
    net::HttpRequest BuildHttpRequest(std::string body, bool streaming) const;

    llm::ProviderConfig config_;
    const Dialect* dialect_;
    net::HttpClient http_;  // stateless -- see HttpClient's own contract
};

}  // namespace minimal::provider_openai

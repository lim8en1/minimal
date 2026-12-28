// Live structured-output test. Opt-in, because it needs a running llama.cpp
// llama-server: set MINIMAL_LLM_BASE_URL (e.g. http://localhost:8321/v1) and
// MINIMAL_LLM_MODEL (a model it serves). Either unset (the default, and CI),
// it skips. It sends what the agent loop sends a `result: structured_output`
// node on a llamacpp entry -- through the real provider and dialect -- and
// judges the reply as the node plugin does. The offline tests pin the same
// mapping (openai_request, node_plugin).

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "openai-llamacpp/llamacpp_dialect.hpp"
#include "openai_provider.hpp"

#include "../plugins/server/node/response_format.hpp"
#include "../plugins/server/node/schema_cache.hpp"

using namespace minimal;

TEST_CASE("a live llama.cpp honours the node's response schema on a tool-less request",
          "[node][structured_output][live]") {
    const char* base_url = std::getenv("MINIMAL_LLM_BASE_URL");
    if (base_url == nullptr || std::string(base_url).empty()) {
        SKIP("MINIMAL_LLM_BASE_URL not set -- no live backend to talk to");
    }
    const char* model = std::getenv("MINIMAL_LLM_MODEL");
    if (model == nullptr || std::string(model).empty()) {
        SKIP("MINIMAL_LLM_MODEL not set -- name a model the server serves");
    }

    const nlohmann::json schema = nlohmann::json::parse(R"({
        "type": "object",
        "required": ["total", "currency"],
        "additionalProperties": false,
        "properties": {
            "total": {"type": "number"},
            "currency": {"type": "string", "enum": ["EUR", "USD"]}
        }
    })");
    llm::ProviderConfig config;
    config.base_url = base_url;
    config.model_name = model;
    const openai_llamacpp::LlamaCppDialect dialect;
    provider_openai::OpenAiProvider provider(config, dialect);
    REQUIRE(provider.response_schema_support() == llm::ResponseSchemaSupport::kWithoutTools);

    std::vector<llm::Message> messages = {llm::Message{
        llm::Role::User,
        {llm::TextBlock{"The receipt says: Total 12.50 EUR. Reply with the total and currency."}}}};
    llm::ChatRequest request;
    request.model = model;
    request.max_tokens = 128;
    request.messages = messages;
    // The tools stay in the array (the cached prefix), none callable: the
    // one shape llama-server takes a schema in beside tools.
    request.tools.push_back(llm::ToolDefinition{
        "report_failure", "Report that the task cannot be done.",
        {{"type", "object"},
         {"required", {"reason"}},
         {"properties", {{"reason", {{"type", "string"}}}}}},
        false});
    request.tool_choice.kind = llm::ToolChoiceKind::None;
    request.response_schema = llm::ResponseSchema{"result", schema, true};

    const auto response = provider.Complete(request);
    CHECK(response.stop_reason == llm::StopReason::EndTurn);
    const std::string text = llm::TextOf(response.content);
    INFO("reply: " << text);
    node::SchemaCache schemas;
    const auto verdict = node::JudgeReply(text, *schemas.Get(schema));
    INFO("failure: " << verdict.failure.value_or(""));
    REQUIRE(verdict.result.has_value());
    CHECK(verdict.result->at("currency") == "EUR");

    // Callable tools beside a schema are what llama-server refuses -- why the
    // dialect says kWithoutTools and the loop never sends the pair.
    request.tool_choice.kind = llm::ToolChoiceKind::Auto;
    CHECK_THROWS_AS(provider.Complete(request), llm::LlmError);
}

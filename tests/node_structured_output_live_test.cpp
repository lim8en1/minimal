// Live structured-output test. Opt-in, because it needs a running llama.cpp
// llama-server: set MINIMAL_LLM_BASE_URL (e.g. http://localhost:8321/v1) and
// MINIMAL_LLM_MODEL (a model it serves). Either unset (the default, and CI),
// it skips. It sends what the agent loop sends a `result: structured_output`
// node on a llamacpp entry -- through the real provider and dialect -- and
// judges the reply as the node plugin does. The offline tests pin the same
// mapping (openai_request, node_plugin).

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <memory>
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
    // Room for a reasoning model's thinking before the JSON.
    request.max_tokens = 1024;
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

    // The tool-less form a result round sends (the result, or the failure
    // branch): the grammar keeps the reply to one of the two.
    agent::AgentPreset preset;
    preset.tool_config["node"] = {{"output_schema", schema}, {"result", "structured_output"}};
    const std::string key = "node-live";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    auto shared = std::make_shared<node::SchemaCache>();
    const auto format =
        node::BuildResponseFormat(agent::PresetToolContext{preset, key, env, root}, shared);
    REQUIRE(format.has_value());
    REQUIRE(format->tool_less.has_value());
    request.response_schema = format->tool_less;
    const auto tool_less = provider.Complete(request);
    const std::string tool_less_text = llm::TextOf(tool_less.content);
    INFO("tool-less reply: " << tool_less_text);
    // Either branch, never a reply outside the form: the text validates
    // against the tool-less form itself, and the verdict is a result or a
    // reported failure.
    const auto parsed = nlohmann::json::parse(tool_less_text, nullptr, /*allow_exceptions=*/false);
    REQUIRE_FALSE(parsed.is_discarded());
    CHECK(shared->Get(format->tool_less->schema)->Validate(parsed).empty());
    const auto tool_less_verdict = format->accept(tool_less_text);
    CHECK((tool_less_verdict.result.has_value() || tool_less_verdict.reported));

    // Callable tools beside a schema are what llama-server refuses -- why the
    // dialect says kWithoutTools and the loop never sends the pair. Pinned
    // against the server, so a llama-server that starts taking the pair
    // fails here and the dialect's answer can be revisited.
    request.tool_choice.kind = llm::ToolChoiceKind::Auto;
    try {
        (void)provider.Complete(request);
        FAIL("llama-server took a response schema beside callable tools");
    } catch (const llm::LlmError& error) {
        CHECK(std::string(error.what()).find("tools") != std::string::npos);
    }
}

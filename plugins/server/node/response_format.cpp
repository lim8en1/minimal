#include "response_format.hpp"

#include <cctype>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "node_config.hpp"
#include "policy.hpp"

#include "minimal/common/utf8.hpp"
#include "minimal/llm/json_depth.hpp"

namespace minimal::node {
namespace {

// What the model cannot infer from the schema the request carries: that the
// final reply IS the result (so it does not end in prose, or narrate around
// the JSON), and that a task its input does not support is reported, never met
// by a value invented to pass. The schema is in the text too: a backend that
// can only enforce it on a tool-less request (llama.cpp) decodes the other
// replies freely, and the model must know the form to write it.
constexpr const char* kBrief =
    "When the task is done, end it with your final reply: that reply is the task's "
    "result. Write it as JSON alone -- no prose, and no code fence around it -- and make "
    "it validate against the schema below. Tool calls before it are fine; text you "
    "write alongside a tool call is not the result. Never invent a value, or shape one "
    "only to pass validation: a property the schema does not require may be left out "
    "when the task's input lacks it. If the input does not support a valid result, call "
    "report_failure with the reason instead of replying. If tools are disabled for your "
    "reply, report that failure in the reply itself instead, as {\"report_failure\": "
    "{\"reason\": \"...\"}}.";

// The failure branch of the tool-less form, {"report_failure": {"reason": ..}}:
// report_failure's own arguments, under its name.
constexpr const char* kFailureKey = "report_failure";

nlohmann::json FailureForm() {
    return nlohmann::json{
        {"type", "object"},
        {"required", nlohmann::json::array({kFailureKey})},
        {"additionalProperties", false},
        {"properties",
         {{kFailureKey,
           {{"type", "object"},
            {"required", nlohmann::json::array({"reason"})},
            {"additionalProperties", false},
            {"properties", {{"reason", {{"type", "string"}}}}}}}}}};
}

// The result's schema or the failure form, for a reply with tools off. The
// schema's definitions (and its $id/$schema) move to the new root, where its
// "#/..." references now resolve.
nlohmann::json ToolLessSchema(const nlohmann::json& output_schema) {
    nlohmann::json branch = output_schema;
    nlohmann::json root = nlohmann::json::object();
    for (const char* key : {"$defs", "definitions", "$id", "$schema"}) {
        if (const auto it = branch.find(key); it != branch.end()) {
            root[key] = *it;
            branch.erase(key);
        }
    }
    root["anyOf"] = nlohmann::json::array({std::move(branch), FailureForm()});
    return root;
}

// The reason a failure-form reply carries, when it is one: exactly
// {"report_failure": {"reason": <string>}}. A blank reason is still the
// form (the schema cannot rule one out everywhere), reported as such.
std::optional<std::string> FailureReason(const nlohmann::json& value) {
    if (!value.is_object() || value.size() != 1) return std::nullopt;
    const auto failure = value.find(kFailureKey);
    if (failure == value.end() || !failure->is_object() || failure->size() != 1) {
        return std::nullopt;
    }
    const auto reason = failure->find("reason");
    if (reason == failure->end() || !reason->is_string()) return std::nullopt;
    const std::string text = reason->get<std::string>();
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
        return std::string("the final reply reported a failure without a reason");
    }
    return text;
}

std::string_view Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

// The inside of one code fence around the whole text ("```json\n...\n```"),
// else the text: a model writing freely (a backend that enforces the form
// only on a tool-less request) often fences JSON, and the fence is no part of
// the value.
std::string_view Unfenced(std::string_view text) {
    constexpr std::string_view kFence = "```";
    if (text.size() < 2 * kFence.size() || text.substr(0, kFence.size()) != kFence ||
        text.substr(text.size() - kFence.size()) != kFence) {
        return text;
    }
    const auto newline = text.find('\n');
    if (newline == std::string_view::npos || newline + kFence.size() > text.size()) return text;
    const std::string_view inner =
        text.substr(newline + 1, text.size() - kFence.size() - (newline + 1));
    // A fence line inside means several blocks, not one around the whole (a
    // fence inside a string value is no line of its own).
    if (inner.find("\n```") != std::string_view::npos) return text;
    return Trim(inner);
}

// The reply's first line, capped, its control bytes shown as '?': it lands on
// stderr and in the server log.
std::string Quoted(std::string_view text) {
    std::string quoted(text.substr(0, text.find('\n')));
    const bool cut = quoted.size() > kQuotedReplyChars || quoted.size() < text.size();
    if (cut) quoted = common::TruncateUtf8Bytes(quoted, kQuotedReplyChars);
    for (char& c : quoted) {
        if (std::iscntrl(static_cast<unsigned char>(c)) != 0) c = '?';
    }
    return "\"" + quoted + (cut ? "...\"" : "\"");
}

}  // namespace

agent::ResponseVerdict JudgeReply(std::string_view text, const CompiledSchema& schema) {
    agent::ResponseVerdict verdict;
    const std::string_view body = Unfenced(Trim(text));
    if (body.empty()) {
        verdict.failure = "the final reply is empty: it carries no result";
        return verdict;
    }
    nlohmann::json value = nlohmann::json::value_t::discarded;
    if (llm::JsonDepthWithinLimit(body)) {
        value = nlohmann::json::parse(body.begin(), body.end(), nullptr, /*allow_exceptions=*/false);
    }
    if (value.is_discarded()) {
        verdict.failure = "the final reply is not a JSON value, so it carries no result: " +
                          Quoted(body);
        return verdict;
    }
    const auto violations = schema.Validate(value);
    // The failure form (the tool-less request's other branch): its reason is
    // the turn's failure, as a report_failure call's would be.
    if (!violations.empty()) {
        if (auto reason = FailureReason(value)) {
            verdict.failure = std::move(*reason);
            verdict.reported = true;
            return verdict;
        }
        verdict.failure = "the final reply does not validate against the result's schema:\n" +
                          FormatViolations(violations);
        return verdict;
    }
    verdict.result = std::move(value);
    return verdict;
}

std::optional<agent::ResponseFormat> BuildResponseFormat(const agent::PresetToolContext& context,
                                                         std::shared_ptr<SchemaCache> schemas) {
    const nlohmann::json* slice = FindNodeSlice(context.preset.tool_config);
    if (slice == nullptr) return std::nullopt;
    NodeConfig config;
    std::shared_ptr<const CompiledSchema> compiled;
    try {
        config = ParseNodeConfig(*slice);
        if (config.result != ResultMode::kStructuredOutput) return std::nullopt;
        compiled = schemas->Get(*config.output_schema);
    } catch (const std::exception& error) {
        // submit_result's builder ran first and names these more precisely;
        // reached only if it did not (a plugin load without it).
        throw std::invalid_argument("agent preset '" + context.preset_key + "': " + error.what());
    }
    agent::ResponseFormat format;
    format.schema.name = kResponseSchemaName;
    format.schema.schema = *config.output_schema;
    // Exact enforcement where the backend has a loose mode too (OpenAI): the
    // same test submit_result's definition is sent strict by. The verdict
    // validates either way.
    format.schema.strict = IsStrictCompatible(*config.output_schema);
    // With tools off, report_failure's exit rides the form. Never strict: a
    // root anyOf is outside OpenAI's strict subset.
    format.tool_less =
        llm::ResponseSchema{kResponseSchemaName, ToolLessSchema(*config.output_schema), false};
    format.accept = [compiled = std::move(compiled)](std::string_view text) {
        return JudgeReply(text, *compiled);
    };
    return format;
}

std::vector<llm::ContextSection> ResponseBrief(const agent::PresetToolContext& context) {
    const auto config = ParsedNodeConfig(context.preset.tool_config);
    if (!config || config->result != ResultMode::kStructuredOutput) return {};
    std::string body = kBrief;
    body += "\n\nSchema:\n" + config->output_schema->dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    if (!config->description.empty()) body += "\n\n" + config->description;
    return {llm::ContextSection{"Result", std::move(body), ""}};
}

}  // namespace minimal::node

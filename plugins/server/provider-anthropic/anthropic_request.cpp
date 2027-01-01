#include "anthropic_request.hpp"
#include "anthropic_thinking.hpp"
#include "api_limits.hpp"
#include "policy.hpp"

#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <variant>

namespace minimal::provider_anthropic {

namespace {

// Structural keys: (re)written from ChatRequest's own members below, so any
// `parameters` key of the same name is dropped rather than passed through --
// see anthropic_request.hpp's header comment and provider-openai's identical
// rule. `cache_ttl` is consumed here (it drives the system block's
// `cache_control.ttl`, below) and must never leak through as a bogus
// top-level Anthropic field.
const std::set<std::string_view>& StructuralKeys() {
    static const std::set<std::string_view> keys = {
        "model",  "messages", "stream", "tools",         "tool_choice",
        "system", "max_tokens", "cache_control", "cache_ttl"};
    return keys;
}

void AppendKey(std::string& out, std::string_view key) {
    out += '"';
    out += key;
    out += "\":";
}

// The replace error handler keeps invalid UTF-8 (e.g. a binary tool result)
// from throwing type_error.316 out of the builder: it becomes U+FFFD instead.
// Every dump in this builder goes through here, as in provider-openai:
// parameter values, replayed tool inputs and tool schemas come from configs,
// plugins and MCP servers, and one bad byte in any of them failed every later
// request of the session.
std::string Dump(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void AppendStringValue(std::string& out, std::string_view value) {
    // nlohmann for the escaping only, not the structure -- O(this string's
    // length), never O(the history), same as provider-openai.
    out += Dump(nlohmann::json(value));
}

// Whitespace-only text is treated as absent on the wire. The APIs trim it to
// empty and then reject the request -- Anthropic's "text content blocks must
// contain non-whitespace text", strict OpenAI-compatible backends' "Each
// message must include content or tool calls" -- and a PERSISTED row of it
// (a model turn that was just "\n", a command whose output was a bare
// newline) wedges the session: it is resent on every later request.
bool IsBlank(std::string_view text) {
    return text.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos;
}

std::string JoinResultContent(const std::vector<llm::ToolResultContentBlock>& content) {
    std::string joined;
    for (const auto& block : content) {
        // ToolResultContentBlock is variant<TextBlock> only -- see message.hpp.
        joined += std::get<llm::TextBlock>(block).text;
    }
    // A tool result cannot be dropped (its tool_use needs it), so a blank one
    // becomes a visible marker -- also truer to what the operator saw than
    // silence. The executor already does this for new results; this covers
    // rows persisted before it did.
    if (IsBlank(joined)) return "(no output)";
    return joined;
}

std::string CacheTtl(const nlohmann::json& parameters) {
    if (parameters.is_object() && parameters.contains("cache_ttl")) {
        // A number or null used to fall back to the default unannounced.
        if (!parameters.at("cache_ttl").is_string()) {
            throw std::invalid_argument("cache_ttl must be \"5m\" or \"1h\" (got " +
                                        Dump(parameters.at("cache_ttl")) + ")");
        }
        const std::string ttl = parameters.at("cache_ttl").get<std::string>();
        // The API accepts exactly two values (README documents both); anything
        // else reaches the wire verbatim and fails there as an opaque 400.
        // Fail here with a name instead.
        if (ttl != "5m" && ttl != "1h") {
            throw std::invalid_argument(
                "cache_ttl must be \"5m\" or \"1h\" (got \"" + ttl + "\")");
        }
        return ttl;
    }
    return "";  // "" means the default 5-minute TTL: omit the "ttl" key entirely
}

// A budgeted `thinking` object refit to THIS request's output cap. The variant
// was derived against the model's full cap, but the request builder shrinks
// max_tokens as the context fills (FitOutputCap), and the API rejects
// budget_tokens >= max_tokens -- a long session would start 400ing late. Same
// rule as AnthropicVariantParams: keep 1k of visible output, and drop thinking
// when not even the 1024-token minimum budget fits. nullopt = omit the key.
// Anything that is not a budgeted object passes through untouched.
std::optional<nlohmann::json> FitThinking(const nlohmann::json& thinking, int max_tokens) {
    // std::in_place: nlohmann::json's own conversions make a bare json ->
    // optional<json> conversion ambiguous.
    using Fitted = std::optional<nlohmann::json>;
    if (!thinking.is_object() || thinking.value("type", "") != "enabled" ||
        !thinking.contains("budget_tokens") || !thinking.at("budget_tokens").is_number_integer()) {
        return Fitted(std::in_place, thinking);
    }
    if (max_tokens < kMinThinkingBudgetTokens + kReservedVisibleOutputTokens) return std::nullopt;
    const int ceiling = max_tokens - kReservedVisibleOutputTokens;
    if (thinking.at("budget_tokens").get<long long>() <= ceiling) {
        return Fitted(std::in_place, thinking);
    }
    nlohmann::json fitted = thinking;
    fitted["budget_tokens"] = ceiling;
    return Fitted(std::in_place, std::move(fitted));
}

// A request that forces a tool call goes without `thinking`: the API refuses
// the pair. A `tool_choice: final` preset forces only the reminder after a
// prose ending and the yank at a `steps` limit, and those requests are
// cheaper unthought than failed.
bool ForcesCall(const llm::ChatRequest& request) {
    return !request.tools.empty() &&
           (request.tool_choice.kind == llm::ToolChoiceKind::Required ||
            request.tool_choice.kind == llm::ToolChoiceKind::Specific);
}

// Whether a chat body for `request` carries thinking: a `thinking` object
// the builder writes (not dropped for a forced call or an output cap too
// small for a budget) whose type is not "disabled".
bool ThinkingOn(const llm::ChatRequest& request) {
    if (!request.parameters.is_object() || ForcesCall(request)) return false;
    const auto it = request.parameters.find("thinking");
    if (it == request.parameters.end() || !it->is_object()) return false;
    if (request.max_tokens && !FitThinking(*it, *request.max_tokens)) return false;
    const auto type = it->find("type");
    return type == it->end() || !type->is_string() || type->get<std::string>() != "disabled";
}

// Whether `key: value` may go with thinking on (see the header).
bool SamplingFitsThinking(std::string_view key, const nlohmann::json& value) {
    if (key == "top_k") return false;
    if (key == "temperature") {
        return value.is_number() && value.get<double>() == kThinkingTemperature;
    }
    if (key == "top_p") {
        return value.is_number() && value.get<double>() >= kThinkingMinTopP &&
               value.get<double>() <= kThinkingMaxTopP;
    }
    return true;
}

}  // namespace

std::vector<std::string> SamplingDroppedForThinking(const llm::ChatRequest& request) {
    std::vector<std::string> dropped;
    if (!ThinkingOn(request)) return dropped;
    for (const auto& [key, value] : request.parameters.items()) {
        if (StructuralKeys().count(key) == 0 && !SamplingFitsThinking(key, value)) {
            dropped.push_back(key);
        }
    }
    return dropped;
}

std::string SessionIdHeaderValue(const llm::ChatRequest& request) {
    if (request.session_id.empty()) return {};
    if (!request.parameters.is_object()) return request.session_id;
    const auto it = request.parameters.find("session_id");
    if (it == request.parameters.end()) return request.session_id;
    if (it->is_boolean()) return it->get<bool>() ? request.session_id : std::string{};
    // A string (or any other JSON value) passes through the body verbatim as
    // a STATIC routing key -- OpenRouter's body form takes precedence over
    // the header, so the header must not double it up.
    return {};
}

nlohmann::json ToAnthropicTools(const std::vector<llm::ToolDefinition>& tools) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& tool : tools) {
        // No {"type":"function","function":{...}} wrapper: Anthropic's tool
        // object is {name, description, input_schema} directly, matching
        // llm::ToolDefinition almost verbatim.
        out.push_back({{"name", tool.name},
                       {"description", tool.description},
                       {"input_schema", tool.input_schema}});
        if (tool.strict) out.back()["strict"] = true;
    }
    return out;
}

nlohmann::json ToAnthropicToolChoice(const llm::ToolChoiceSpec& choice) {
    switch (choice.kind) {
        case llm::ToolChoiceKind::Auto:
            return nlohmann::json{{"type", "auto"}};
        case llm::ToolChoiceKind::None:
            return nlohmann::json{{"type", "none"}};
        case llm::ToolChoiceKind::Required:
            return nlohmann::json{{"type", "any"}};
        case llm::ToolChoiceKind::Specific:
            // "set iff kind == Specific" is the struct's own contract --
            // same unchecked-dereference guard as provider-openai's.
            if (!choice.tool_name) {
                throw std::invalid_argument(
                    "ToolChoiceKind::Specific requires tool_name to be set");
            }
            return nlohmann::json{{"type", "tool"}, {"name", *choice.tool_name}};
    }
    return nlohmann::json{{"type", "auto"}};
}

std::string BuildRequestBody(const llm::ChatRequest& request, bool stream, BodyFor purpose) {
    const bool count = purpose == BodyFor::kCountTokens;
    if (!count && !request.max_tokens) {
        throw std::invalid_argument(
            "anthropic requires max_tokens; set \"discover\": true on the provider in "
            "providers.json (each model's cap comes from /v1/models), or set max_tokens on the "
            "model or provider");
    }

    // Checked before any of the history is serialized, and once for both
    // breakpoints that carry it.
    const std::string ttl = CacheTtl(request.parameters);

    std::string out;

    out += '{';
    bool first_key = true;

    // 1. parameters first, verbatim minus structural names. A boolean
    //    "session_id" is consumed like cache_ttl: the session's routing key
    //    rides the x-session-id HEADER (see AnthropicProvider), and a bare
    //    JSON true reaching the body would be a bogus top-level field the
    //    real API rejects. A string value passes through verbatim -- a static
    //    routing key the user chose to put on the body (OpenRouter's body
    //    form takes precedence over the header there).
    //    A request that forces a tool call goes without `thinking`
    //    (ForcesCall), and one with thinking on without the sampling values
    //    thinking refuses (the header).
    const bool forces_call = ForcesCall(request);
    const bool thinking_on = !count && ThinkingOn(request);
    if (request.parameters.is_object()) {
        for (const auto& [key, value] : request.parameters.items()) {
            if (StructuralKeys().count(key) != 0) continue;
            if (key == "session_id" && value.is_boolean()) continue;
            if (key == "thinking" && forces_call) continue;
            if (count && key != "thinking") continue;
            if (thinking_on && !SamplingFitsThinking(key, value)) continue;
            std::optional<nlohmann::json> fitted;
            if (key == "thinking" && request.max_tokens) {
                fitted = FitThinking(value, *request.max_tokens);
                if (!fitted) continue;
            }
            if (!first_key) out += ',';
            first_key = false;
            AppendStringValue(out, key);
            out += ':';
            out += Dump(fitted ? *fitted : value);
        }
    }

    // 2. Structural fields, always written from ChatRequest's own members.
    if (!first_key) out += ',';
    first_key = false;
    AppendKey(out, "model");
    AppendStringValue(out, request.model);

    if (!count) out += R"(,"max_tokens":)" + std::to_string(*request.max_tokens);

    if (request.system) {
        // A one-element block array, not a bare string, so it can carry a
        // cache_control breakpoint -- see the header comment. Tools render
        // before system on the wire, so this one marker caches both.
        out += R"(,"system":[{"type":"text","text":)";
        AppendStringValue(out, *request.system);
        out += R"(,"cache_control":{"type":"ephemeral")";
        if (!ttl.empty()) {
            out += R"(,"ttl":)";
            AppendStringValue(out, ttl);
        }
        out += "}}]";
    }

    out += R"(,"messages":)";
    out += '[';
    // Consecutive llm::Messages of the SAME role are folded into one
    // Anthropic message (see the header comment: strict alternation is
    // enforced server-side, unlike OpenAI). One open "logical message" is
    // tracked at a time; role changes (or running out of messages) close it.
    // A message whose every block was dropped (an assistant turn consisting
    // only of UNSIGNED thinking blocks, or a zero-block message) is SKIPPED
    // ENTIRELY -- emitting "content":[] is an outright API rejection, and
    // closing the run around it would split its neighbors into consecutive
    // same-role wire messages. A turn of SIGNED thinking renders normally:
    // it is replayable content.
    bool first_wire_message = true;
    bool has_open_message = false;
    llm::Role open_role = llm::Role::User;
    std::string open_content;
    bool first_block_in_open = true;

    const auto close_open_message = [&] {
        if (!has_open_message) return;
        if (!first_wire_message) out += ',';
        first_wire_message = false;
        out += R"({"role":")";
        out += (open_role == llm::Role::User ? "user" : "assistant");
        out += R"(","content":[)";
        out += open_content;
        out += "]}";
        has_open_message = false;
        open_content.clear();
        first_block_in_open = true;
    };

    for (const auto& message : request.messages) {
        // Render THIS message's blocks into a local buffer first: only a
        // non-empty result joins (or opens) a logical run, so a fully-dropped
        // message is invisible to the folding and can never split a run or
        // emit an empty content array.
        std::string message_content;
        bool first_block_of_message = true;
        const auto append_block = [&](std::string block_json) {
            if (!first_block_of_message) message_content += ',';
            first_block_of_message = false;
            message_content += std::move(block_json);
        };
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (IsBlank(text->text)) continue;  // see IsBlank
                std::string item = R"({"type":"text","text":)";
                AppendStringValue(item, text->text);
                item += '}';
                append_block(std::move(item));
            } else if (const auto* tool_use = std::get_if<llm::ToolUseBlock>(&block)) {
                std::string item = R"({"type":"tool_use","id":)";
                AppendStringValue(item, tool_use->id);
                item += R"(,"name":)";
                AppendStringValue(item, tool_use->name);
                // Nested JSON object, not a stringified one -- Anthropic's
                // tool_use.input is a real object, unlike OpenAI's
                // tool_calls[].function.arguments string.
                item += R"(,"input":)";
                item += Dump(tool_use->input);
                item += '}';
                append_block(std::move(item));
            } else if (const auto* tool_result = std::get_if<llm::ToolResultBlock>(&block)) {
                std::string item = R"({"type":"tool_result","tool_use_id":)";
                AppendStringValue(item, tool_result->tool_use_id);
                item += R"(,"content":)";
                AppendStringValue(item, JoinResultContent(tool_result->content));
                if (tool_result->is_error) item += R"(,"is_error":true)";
                item += '}';
                append_block(std::move(item));
            } else if (const auto* thinking = std::get_if<llm::ThinkingBlock>(&block)) {
                // Replayable forms only -- see the header comment. A redacted
                // block carries its data verbatim; a signed block round-trips
                // its signature; anything else stays dropped. So does one
                // this model did not provably write -- another model's, or
                // one with no producer: its signature is no proof to this one.
                if (thinking->producer.empty() || thinking->producer != request.model) continue;
                const ThinkingRecord record = ReadThinkingRecord(*thinking);
                std::string item;
                if (record.data) {
                    item = R"({"type":"redacted_thinking","data":)";
                    AppendStringValue(item, *record.data);
                    item += '}';
                    append_block(std::move(item));
                } else if (record.signature) {
                    item = R"({"type":"thinking","thinking":)";
                    AppendStringValue(item, thinking->text);
                    item += R"(,"signature":)";
                    AppendStringValue(item, *record.signature);
                    item += '}';
                    append_block(std::move(item));
                }
            }
        }
        if (message_content.empty()) continue;
        if (!has_open_message || open_role != message.role) {
            close_open_message();
            has_open_message = true;
            open_role = message.role;
            first_block_in_open = true;
        }
        if (!first_block_in_open) open_content += ',';
        first_block_in_open = false;
        open_content += message_content;
    }
    close_open_message();
    // Nothing to send (every message blank or unreplayable): "messages":[]
    // is an opaque 400 from the API; say what is wrong instead, as
    // provider-openai does.
    if (first_wire_message) {
        throw std::invalid_argument("the request has no messages with content to send");
    }
    out += ']';

    if (!count) {
        out += R"(,"stream":)";
        out += stream ? "true" : "false";
    }

    if (!request.tools.empty()) {
        out += R"(,"tools":)";
        out += Dump(ToAnthropicTools(request.tools));
        out += R"(,"tool_choice":)";
        out += Dump(ToAnthropicToolChoice(request.tool_choice));
    }

    // Top-level automatic caching for the growing conversation tail: the API
    // places this on the last cacheable block and moves it forward as
    // `messages` grows, which pairs with the explicit system-block breakpoint
    // above for agent loops (two of the four allowed breakpoints per request);
    // harmless (and simply unused) on the very first turn, when there is
    // nothing yet worth caching here. It carries the same ttl as the system
    // breakpoint: a "1h" setting exists for sessions with long gaps between
    // turns, and a tail left at 5m would expire across exactly those gaps.
    if (!count) {
        out += R"(,"cache_control":{"type":"ephemeral")";
        if (!ttl.empty()) {
            out += R"(,"ttl":)";
            AppendStringValue(out, ttl);
        }
        out += '}';
    }

    out += '}';
    return out;
}

}  // namespace minimal::provider_anthropic

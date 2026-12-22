#include "openai_response.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>

#include "minimal/llm/json_depth.hpp"
#include "openai_error_mapping.hpp"

namespace minimal::provider_openai {
namespace {

// value(key, default) only defaults on ABSENCE -- present-but-null throws
// type_error. The streaming path guarded nulls (finish_reason, usage, ids);
// these helpers sweep the same discipline over the non-streaming parser and
// ParseUsage. is_number_integer also refuses floats: a fractional token count
// silently truncating into a valid-looking limit is the InheritNumber bug
// class (s12.27).
int SafeTokenCount(const nlohmann::json& json, const char* key) {
    if (!json.contains(key) || !json.at(key).is_number_integer()) return 0;
    const std::int64_t value = json.at(key).get<std::int64_t>();
    if (value <= 0) return 0;  // negative or zero: report nothing rather than poison the occupancy
    return static_cast<int>(std::min<std::int64_t>(value, std::numeric_limits<int>::max()));
}

}  // namespace

llm::StopReason MapFinishReason(const std::string& finish_reason) {
    if (finish_reason == "stop") return llm::StopReason::EndTurn;
    if (finish_reason == "length") return llm::StopReason::MaxTokens;
    if (finish_reason == "tool_calls" || finish_reason == "function_call") return llm::StopReason::ToolUse;
    if (finish_reason == "content_filter") return llm::StopReason::ContentFilter;
    if (finish_reason == "refusal") {
        // OpenAI's safety refusal on o-series/gpt-4o. The enum value existed,
        // had a wire mapping and a hook name -- and was produced by nothing:
        // refusals degraded to Unknown and surfaced as a generic truncation.
        return llm::StopReason::Refusal;
    }
    return llm::StopReason::Unknown;
}

llm::Usage ParseUsage(const nlohmann::json& usage_json) {
    llm::Usage usage;
    usage.input_tokens = SafeTokenCount(usage_json, "prompt_tokens");
    usage.output_tokens = SafeTokenCount(usage_json, "completion_tokens");

    // OpenAI-shape backends report cached prompt tokens under
    // prompt_tokens_details.cached_tokens (OpenAI itself, OpenRouter's
    // normalized accounting); DeepSeek's native API uses flat
    // prompt_cache_hit_tokens instead. Same quantity, two shapes.
    int cached = 0;
    if (usage_json.contains("prompt_tokens_details") && usage_json["prompt_tokens_details"].is_object()) {
        cached = SafeTokenCount(usage_json["prompt_tokens_details"], "cached_tokens");
    }
    if (cached == 0) {
        cached = SafeTokenCount(usage_json, "prompt_cache_hit_tokens");
    }
    usage.cache_read_input_tokens = cached;
    // prompt_tokens INCLUDES the cached tokens (OpenAI semantics); everything
    // downstream -- cost_model's input+cache_read pricing, cumulative input
    // totals -- assumes the Anthropic convention where input_tokens EXCLUDES
    // them. Subtract here, once, at the adapter boundary: cached prompt tokens
    // are billed at the cache-read rate, never twice (full rate + read rate).
    usage.input_tokens = std::max(0, usage.input_tokens - cached);
    // cache_creation_input_tokens has no OpenAI equivalent -- stays 0.
    return usage;
}


std::string SynthesizedCallId(const std::string& response_id, std::size_t ordinal) {
    // The response id is unique per completion, so it keeps a replayed
    // history's ids distinct; a backend that sends none gets a random one.
    std::string base = response_id;
    if (base.empty()) {
        std::random_device entropy;
        base = std::to_string(entropy()) + std::to_string(entropy());
    }
    return "call_" + base + "_" + std::to_string(ordinal);
}

bool IsErrorFinishReason(const nlohmann::json& choice) {
    return choice.is_object() && choice.contains("finish_reason") &&
           choice.at("finish_reason").is_string() &&
           choice.at("finish_reason").get<std::string>() == "error";
}

llm::LlmError FinishReasonError() {
    // OpenRouter's in-band failure marker, seen without the `error` object
    // that normally names the cause. The completion did not happen; a
    // ServerError retries it.
    return llm::LlmError(llm::LlmErrorCategory::ServerError,
                         "the backend ended the response with finish_reason \"error\"");
}

llm::ChatResponse ParseNonStreamingResponse(const nlohmann::json& body) {
    // A 200 carrying an error (a gateway that failed after committing to
    // the status): classified from the backend's own words, not reported as
    // "key 'choices' not found".
    if (CarriesError(body)) throw ClassifyInBandError(body);
    try {
        llm::ChatResponse response;
        // Same present-but-null discipline as everywhere else: `"id": null`
        // must degrade to empty, not kill the turn as a type_error.
        response.id = body.contains("id") && !body.at("id").is_null()
                          ? body.at("id").get<std::string>()
                          : "";
        response.model = body.contains("model") && !body.at("model").is_null()
                             ? body.at("model").get<std::string>()
                             : "";

        const auto& choices = body.at("choices");
        if (choices.empty()) throw OpenAiParseError("OpenAI response has no choices");
        const auto& choice = choices.at(0);
        if (IsErrorFinishReason(choice)) throw FinishReasonError();
        const auto& message = choice.at("message");

        // Reasoning, two wire spellings -- "reasoning_content" (DeepSeek/GLM
        // and most OpenAI-compatible proxies) and "reasoning" (OpenRouter).
        // Captured as a ThinkingBlock ahead of the text, the position the
        // streaming path's blocks arrive in; unsigned, so the request
        // builder drops it from replay history.
        for (const char* key : {"reasoning_content", "reasoning"}) {
            if (message.contains(key) && message.at(key).is_string()) {
                std::string reasoning = message.at(key).get<std::string>();
                if (!reasoning.empty()) {
                    response.content.push_back(
                        llm::ThinkingBlock{std::move(reasoning), std::nullopt, std::nullopt});
                }
                break;   // first spelling present wins; never both
            }
        }

        if (message.contains("content") && !message.at("content").is_null()) {
            std::string text = message.at("content").get<std::string>();
            if (!text.empty()) response.content.push_back(llm::TextBlock{text});
        }

        // OpenAI's refusal: a `refusal` string on the message, content null
        // and finish_reason "stop". Read only as finish_reason, it was an
        // empty successful turn -- nothing shown, nothing persisted. Kept as
        // text so the user and the transcript see what the model said.
        bool refused = false;
        if (message.contains("refusal") && message.at("refusal").is_string()) {
            std::string refusal = message.at("refusal").get<std::string>();
            if (!refusal.empty()) {
                response.content.push_back(llm::TextBlock{std::move(refusal)});
                refused = true;
            }
        }

        // A call is added only with an id and a name, the streaming
        // reassembler's rule: one missing reached ToolExecutor as
        // `unknown tool: ` -- an error for a call the model believes it made.
        std::size_t tool_calls = 0;
        const auto add_call = [&](std::string id, std::string name, const nlohmann::json& function) {
            if (id.empty() || name.empty()) return;
            llm::ToolUseBlock block;
            block.id = std::move(id);
            block.name = std::move(name);
            std::string arguments;
            if (function.contains("arguments") && function.at("arguments").is_string()) {
                arguments = function.at("arguments").get<std::string>();
            }
            // A JSON-encoded string inside the body, so the body's own depth
            // guard skipped it; the parser would recurse once per level.
            if (!llm::JsonDepthWithinLimit(arguments)) {
                throw OpenAiParseError("tool-call arguments exceed the JSON nesting limit");
            }
            // Not valid JSON: kept, marked, answered with an error by the
            // loop (llm::ToolUseBlock::malformed_input), as when streamed.
            llm::ParseToolArguments(block, arguments);
            response.content.push_back(std::move(block));
            ++tool_calls;
        };
        const auto string_or_empty = [](const nlohmann::json& node, const char* key) {
            return node.is_object() && node.contains(key) && node.at(key).is_string()
                       ? node.at(key).get<std::string>()
                       : std::string();
        };

        if (message.contains("tool_calls") && message.at("tool_calls").is_array()) {
            for (const auto& tool_call : message.at("tool_calls")) {
                if (!tool_call.is_object() || !tool_call.contains("function")) continue;
                const auto& function = tool_call.at("function");
                add_call(string_or_empty(tool_call, "id"), string_or_empty(function, "name"),
                         function);
            }
        }
        // The legacy single-call shape (pre-tools `functions` API), still what
        // some older OpenAI-compatible backends and proxies return: no id of
        // its own, so one is made up for the tool result to answer.
        if (tool_calls == 0 && message.contains("function_call") &&
            message.at("function_call").is_object()) {
            const auto& function = message.at("function_call");
            add_call(SynthesizedCallId(response.id, 0), string_or_empty(function, "name"), function);
        }

        const bool has_finish_reason =
            choice.contains("finish_reason") && !choice.at("finish_reason").is_null();
        response.stop_reason = has_finish_reason
                                   ? MapFinishReason(choice.at("finish_reason").get<std::string>())
                                   : llm::StopReason::Unknown;
        if (refused && (response.stop_reason == llm::StopReason::EndTurn ||
                        response.stop_reason == llm::StopReason::Unknown)) {
            response.stop_reason = llm::StopReason::Refusal;
        }
        if (body.contains("usage") && !body.at("usage").is_null()) {
            response.usage = ParseUsage(body.at("usage"));
        }
        // Nothing said and no reason given (`{"message":{}}`): not a reply,
        // so not accepted as one -- it would end the turn as an empty success.
        if (response.content.empty() && !has_finish_reason) {
            throw OpenAiParseError("OpenAI response has neither content nor a finish_reason");
        }

        return response;
    } catch (const OpenAiParseError&) {
        throw;
    } catch (const nlohmann::json::exception& error) {
        throw OpenAiParseError(std::string("malformed OpenAI response: ") + error.what());
    }
}

}  // namespace minimal::provider_openai

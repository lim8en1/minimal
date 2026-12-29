#include "anthropic_response.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "anthropic_thinking.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/llm/tool_arguments.hpp"

namespace minimal::provider_anthropic {
namespace {

// Present-but-null discipline, same as provider-openai's SafeTokenCount:
// value() on a present-but-null key throws type_error, so only ABSENCE
// defaults to 0. is_number_integer also refuses floats.
// A string field as given, "" when absent, null or not a string: the
// streaming path's degrade (anthropic_stream_reassembler.cpp), so a proxy's
// `"text": null` is no ParseError here either.
std::string StringOr(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

int SafeTokenCount(const nlohmann::json& json, const char* key) {
    if (!json.contains(key) || !json.at(key).is_number_integer()) return 0;
    const std::int64_t value = json.at(key).get<std::int64_t>();
    if (value <= 0) return 0;
    return static_cast<int>(std::min<std::int64_t>(value, std::numeric_limits<int>::max()));
}

// The byte span of one content block's `input` value.
struct InputSpan {
    std::size_t block = 0;
    std::size_t begin = 0;
    std::size_t end = 0;  // one past its closing bracket
};

// A body nested past kMaxJsonDepth is refused unparsed -- unless every place
// it goes past lies inside some content[i].input: the one place this wire
// carries model-written JSON as a value (the stream sends it as text, through
// llm::ParseToolArguments). Returns those inputs' spans, to be parsed as {}
// and their calls marked. nullopt: too deep anywhere else, or a shape this
// scan does not follow (an escaped key, an unbalanced document), which the
// caller refuses as before. The scan reads the path only as deep as it needs
// -- the top object's key, the content array's index, the block's key -- and
// counts nesting below that, so it uses no stack per level.
std::optional<std::vector<InputSpan>> DeepToolInputs(std::string_view body) {
    struct Level {
        bool object = false;
        bool expect_key = false;
        bool key_escaped = false;
        std::string key;        // objects: the key whose value is being read
        std::size_t index = 0;  // arrays: the element being read
    };
    // The Messages API's shape, not a judgment call: top object, content
    // array, block.
    constexpr std::size_t kPathDepth = 3;  // NOLINT(readability-magic-numbers)
    std::vector<Level> path;               // path[d - 1]: the container at depth d
    path.reserve(kPathDepth);              // key_owner points into it
    std::size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    Level* key_owner = nullptr;  // set while a string is a key at depth <= 3
    std::optional<InputSpan> open_input;
    bool open_input_deep = false;
    std::vector<InputSpan> spans;
    const auto at_block_input = [&] {
        return path.size() == kPathDepth && path[0].object && path[0].key == "content" &&
               !path[1].object && path[2].object && !path[2].expect_key &&
               path[2].key == "input";
    };
    for (std::size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
                if (key_owner != nullptr) key_owner->key_escaped = true;
            } else if (c == '"') {
                in_string = false;
                key_owner = nullptr;
            } else if (key_owner != nullptr) {
                key_owner->key.push_back(c);
            }
            continue;
        }
        Level* level = depth >= 1 && depth <= kPathDepth ? &path[depth - 1] : nullptr;
        switch (c) {
            case '"':
                in_string = true;
                if (level != nullptr && level->object && level->expect_key) {
                    key_owner = level;
                    level->key.clear();
                    level->key_escaped = false;
                }
                break;
            case ':':
                if (level != nullptr && level->object) {
                    level->expect_key = false;
                    // An escaped key never matches: decoding it is the parser's job.
                    if (level->key_escaped) level->key = "\\";
                }
                break;
            case ',':
                if (level != nullptr) {
                    if (level->object) {
                        level->expect_key = true;
                    } else {
                        ++level->index;
                    }
                }
                break;
            case '{':
            case '[':
                if (depth == kPathDepth && at_block_input()) {
                    open_input = InputSpan{path[1].index, i, 0};
                    open_input_deep = false;
                }
                if (++depth <= kPathDepth) path.push_back(Level{c == '{', c == '{', false, {}, 0});
                if (depth > llm::kMaxJsonDepth) {
                    if (!open_input) return std::nullopt;
                    open_input_deep = true;
                }
                break;
            case '}':
            case ']':
                if (depth == 0) return std::nullopt;
                if (depth <= kPathDepth) path.pop_back();
                if (--depth == kPathDepth && open_input) {
                    if (open_input_deep) {
                        open_input->end = i + 1;
                        spans.push_back(*open_input);
                    }
                    open_input.reset();
                }
                break;
            default: break;
        }
    }
    if (in_string || depth != 0) return std::nullopt;
    return spans;
}

llm::ChatResponse ParseResponse(const nlohmann::json& body,
                                const std::vector<std::size_t>& too_deep_blocks) {
    try {
        llm::ChatResponse response;
        response.id = body.contains("id") && !body.at("id").is_null()
                          ? body.at("id").get<std::string>()
                          : "";
        response.model = body.contains("model") && !body.at("model").is_null()
                             ? body.at("model").get<std::string>()
                             : "";

        if (!body.contains("content") || !body.at("content").is_array()) {
            throw AnthropicParseError("anthropic response has no content array");
        }
        std::size_t index = 0;
        for (const auto& block : body.at("content")) {
            const bool too_deep = std::find(too_deep_blocks.begin(), too_deep_blocks.end(),
                                            index++) != too_deep_blocks.end();
            const std::string type = StringOr(block, "type");
            if (too_deep && type != "tool_use") {
                throw AnthropicParseError("response exceeds the JSON nesting limit");
            }
            if (type == "text") {
                std::string text = StringOr(block, "text");
                if (!text.empty()) response.content.push_back(llm::TextBlock{text});
            } else if (type == "thinking") {
                // Signed thinking is replayable; an unsigned block would be
                // dropped at request-build time, so it is emitted here with
                // whatever signature the body carried.
                std::optional<std::string> signature;
                if (block.contains("signature") && block.at("signature").is_string()) {
                    signature = block.at("signature").get<std::string>();
                }
                response.content.push_back(
                    SignedThinking(StringOr(block, "thinking"), std::move(signature)));
            } else if (type == "redacted_thinking") {
                // Without its data blob there is nothing to replay or show:
                // an empty block, as an unsigned one.
                response.content.push_back(
                    block.contains("data") && block.at("data").is_string()
                        ? RedactedThinking(block.at("data").get<std::string>())
                        : llm::ThinkingBlock{});
            } else if (type == "tool_use") {
                llm::ToolUseBlock tool_use;
                tool_use.id = block.at("id").get<std::string>();
                tool_use.name = block.at("name").get<std::string>();
                if (too_deep) {
                    llm::MarkToolInputTooDeep(tool_use);
                } else {
                    // A null or non-object input is no arguments: {} as when
                    // absent, never a value a tool's schema check trips on.
                    const auto input = block.find("input");
                    tool_use.input = input != block.end() && input->is_object()
                                         ? *input
                                         : nlohmann::json::object();
                }
                response.content.push_back(std::move(tool_use));
            }
        }

        response.stop_reason =
            body.contains("stop_reason") && !body.at("stop_reason").is_null()
                ? MapStopReason(body.at("stop_reason").get<std::string>())
                : llm::StopReason::Unknown;
        if (body.contains("usage") && !body.at("usage").is_null()) {
            response.usage = ParseUsage(body.at("usage"));
        }

        return response;
    } catch (const AnthropicParseError&) {
        throw;
    } catch (const nlohmann::json::exception& error) {
        throw AnthropicParseError(std::string("malformed anthropic response: ") + error.what());
    }
}

}  // namespace

llm::StopReason MapStopReason(const std::string& stop_reason) {
    if (stop_reason == "end_turn") return llm::StopReason::EndTurn;
    if (stop_reason == "max_tokens") return llm::StopReason::MaxTokens;
    if (stop_reason == "stop_sequence") return llm::StopReason::StopSequence;
    if (stop_reason == "tool_use") return llm::StopReason::ToolUse;
    if (stop_reason == "refusal") return llm::StopReason::Refusal;
    // "pause_turn" is a server-tool (web search/code execution) continuation
    // signal -- this harness runs no server tools, so it should never arrive,
    // but a future backend sending it must degrade rather than crash.
    return llm::StopReason::Unknown;
}

llm::Usage ParseUsage(const nlohmann::json& usage_json) {
    llm::Usage usage;
    usage.input_tokens = SafeTokenCount(usage_json, "input_tokens");
    usage.output_tokens = SafeTokenCount(usage_json, "output_tokens");
    // Direct fields, unlike OpenAI's nested prompt_tokens_details.cached_tokens
    // (and OpenAI has no cache-write counterpart at all).
    usage.cache_read_input_tokens = SafeTokenCount(usage_json, "cache_read_input_tokens");
    usage.cache_creation_input_tokens = SafeTokenCount(usage_json, "cache_creation_input_tokens");
    return usage;
}

llm::ChatResponse ParseNonStreamingResponse(const nlohmann::json& body) {
    return ParseResponse(body, {});
}

llm::ChatResponse ParseNonStreamingResponseBody(std::string_view body) {
    if (llm::JsonDepthWithinLimit(body)) return ParseResponse(nlohmann::json::parse(body), {});
    const auto spans = DeepToolInputs(body);
    if (!spans || spans->empty()) {
        throw AnthropicParseError("response exceeds the JSON nesting limit");
    }
    // Each too-deep input becomes {} before anything parses: what remains is
    // within the limit, since the scan found every excess inside one of them.
    std::string flattened;
    flattened.reserve(body.size());
    std::vector<std::size_t> blocks;
    std::size_t from = 0;
    for (const auto& span : *spans) {
        flattened.append(body.substr(from, span.begin - from));
        flattened.append("{}");
        from = span.end;
        blocks.push_back(span.block);
    }
    flattened.append(body.substr(from));
    return ParseResponse(nlohmann::json::parse(flattened), blocks);
}

}  // namespace minimal::provider_anthropic

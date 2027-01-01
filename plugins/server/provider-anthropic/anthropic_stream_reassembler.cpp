#include "anthropic_stream_reassembler.hpp"

#include <limits>

#include <nlohmann/json.hpp>

#include "anthropic_error_mapping.hpp"
#include "anthropic_response.hpp"
#include "anthropic_thinking.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/common/units.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/llm/tool_arguments.hpp"

namespace minimal::provider_anthropic {
namespace {

// Total content one stream may accumulate -- text, thinking, and tool-input
// fragments. Same reasoning and same cap as provider-openai's: the SSE
// parser bounds individual LINES, nothing bounds the TOTAL, and a server
// drip-feeding just under the idle timeout would otherwise grow this
// forever while the session worker hangs.

void Accumulate(std::size_t& total, std::size_t bytes) {
    total += bytes;
    if (total > llm::kMaxStreamContentBytes) {
        throw AnthropicParseError("stream content exceeded " + std::to_string(llm::kMaxStreamContentBytes) +
                         " bytes; refusing to accumulate more");
    }
}

// The content_block index comes straight off the wire, so it is
// attacker-influenced -- and blocks_.resize(index + 1) trusted it: an index
// of SIZE_MAX overflowed the addition, and even a "modest" 5,000,000
// allocated ~700 MB of Blocks in one step, bypassing the content budget
// Accumulate() enforces on delta CONTENT (the Block vector itself is not
// content). No real message approaches this many blocks, so anything at or
// beyond the ceiling is a malformed stream, reported on the same
// AnthropicParseError channel as bad frame JSON.

std::size_t CheckedBlockIndex(std::size_t index) {
    if (index + 1 < index || index >= llm::kMaxStreamBlocks) {
        throw AnthropicParseError("stream event named an implausible content_block index (" +
                                  std::to_string(index) + ")");
    }
    return index;
}

// value(key, default) throws type_error when the key is PRESENT but null (or
// any non-matching type) -- only absence takes the default. The OpenAI
// reassembler documents the failure class: a proxy emitting `"text": null`
// in a keepalive frame killed the turn as a non-retryable ParseError. These
// guarded reads degrade a present-but-null field to the default, the same
// posture provider-openai sweeps across its streaming path.
std::string StringOr(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

// The index as given, 0 when absent or null (a field present but null
// degrades, as everywhere in this parser). A number that is no index -- a
// float (1e300 cast to an integer is undefined), a negative -- comes back as
// SIZE_MAX, which CheckedBlockIndex refuses like any implausible index.
std::size_t IndexOr(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number()) return 0;
    if (it->is_number_unsigned()) return static_cast<std::size_t>(it->get<std::uint64_t>());
    if (!it->is_number_integer() || it->get<std::int64_t>() < 0) {
        return std::numeric_limits<std::size_t>::max();
    }
    return static_cast<std::size_t>(it->get<std::int64_t>());
}

}  // namespace

bool AnthropicStreamReassembler::FeedFrame(std::string_view data, const llm::StreamEventSink& sink) {
    nlohmann::json event;
    try {
        if (!llm::JsonDepthWithinLimit(data)) {
            throw AnthropicParseError("stream event exceeds the JSON nesting limit");
        }
        event = nlohmann::json::parse(data);
    } catch (const nlohmann::json::exception& error) {
        throw AnthropicParseError(std::string("malformed stream event: ") + error.what());
    }

    // The dispatch's .at() reads throw nlohmann's exceptions on a frame of
    // the wrong shape; the documented channel is AnthropicParseError.
    try {
        return Dispatch(event, data, sink);
    } catch (const nlohmann::json::exception& error) {
        throw AnthropicParseError(std::string("malformed stream event: ") + error.what());
    }
}

bool AnthropicStreamReassembler::Dispatch(const nlohmann::json& event, std::string_view data,
                                          const llm::StreamEventSink& sink) {
    const std::string type = StringOr(event, "type");

    // An error payload that arrived without its `event: error` line (a proxy
    // that drops event names): the provider classifies named ones before
    // FeedFrame; this one would otherwise fall through as an unknown type.
    if (type == "error") throw ClassifyErrorEventData(data);

    if (type == "message_start") {
        const auto& message = event.at("message");
        id_ = StringOr(message, "id");
        model_ = StringOr(message, "model");
        message_started_ = true;
        if (message.contains("usage") && !message.at("usage").is_null()) {
            usage_ = ParseUsage(message.at("usage"));
        }
        if (sink && !sink(llm::MessageStartEvent{id_, model_})) return false;
        if (sink && !sink(llm::UsageEvent{usage_})) return false;
        return true;
    }

    if (type == "content_block_start") {
        const std::size_t index = CheckedBlockIndex(IndexOr(event, "index"));
        const auto& content_block = event.at("content_block");
        const std::string block_type = StringOr(content_block, "type");
        if (index >= blocks_.size()) blocks_.resize(index + 1);
        blocks_[index].announced = true;

        if (block_type == "tool_use") {
            blocks_[index].kind = Block::Kind::ToolUse;
            blocks_[index].id = StringOr(content_block, "id");
            blocks_[index].name = StringOr(content_block, "name");
            // Kept until Finalize like content, so charged like it: 4096
            // blocks of wire-sized ids would otherwise ride outside the cap.
            Accumulate(accumulated_bytes_, blocks_[index].id.size() + blocks_[index].name.size());
            // Anthropic starts every tool_use with `input: {}` and streams the
            // arguments; a proxy may carry them here instead. Used only when
            // no input_json_delta arrives (Finalize).
            if (const auto input = content_block.find("input");
                input != content_block.end() && input->is_object() && !input->empty()) {
                blocks_[index].start_input = input->dump();
                Accumulate(accumulated_bytes_, blocks_[index].start_input.size());
            }
            if (sink &&
                !sink(llm::ToolUseStartEvent{static_cast<int>(index), blocks_[index].id,
                                             blocks_[index].name})) {
                return false;
            }
        } else if (block_type == "thinking" || block_type == "redacted_thinking") {
            blocks_[index].kind = Block::Kind::Thinking;
            // redacted_thinking carries its opaque data blob on the START
            // event (it never deltas); ordinary thinking accumulates text via
            // thinking_delta and its signature via signature_delta.
            if (block_type == "redacted_thinking" && content_block.contains("data") &&
                content_block.at("data").is_string()) {
                blocks_[index].redacted_data = content_block.at("data").get<std::string>();
                Accumulate(accumulated_bytes_, blocks_[index].redacted_data->size());
            }
            // No dedicated "block started" event for text/thinking in
            // stream_event.hpp -- the first delta implies it, same as
            // provider-openai's text blocks. A seed the start carries (empty
            // from Anthropic; a proxy may fill it) is that first delta.
            if (block_type == "thinking") {
                // A proxy that delivers a whole block on its start carries
                // the signature there too; no signature_delta follows.
                if (std::string signature = StringOr(content_block, "signature"); !signature.empty()) {
                    Accumulate(accumulated_bytes_, signature.size());
                    blocks_[index].signature = std::move(signature);
                }
                std::string seed = StringOr(content_block, "thinking");
                if (!seed.empty()) {
                    Accumulate(accumulated_bytes_, seed.size());
                    blocks_[index].text += seed;
                    if (sink && !sink(llm::ThinkingDeltaEvent{static_cast<int>(index), seed})) {
                        return false;
                    }
                }
            }
        } else {
            blocks_[index].kind = Block::Kind::Text;
            std::string seed = StringOr(content_block, "text");
            if (!seed.empty()) {
                Accumulate(accumulated_bytes_, seed.size());
                blocks_[index].text += seed;
                if (sink && !sink(llm::TextDeltaEvent{static_cast<int>(index), seed})) return false;
            }
        }
        return true;
    }

    if (type == "content_block_delta") {
        const std::size_t index = CheckedBlockIndex(IndexOr(event, "index"));
        if (index >= blocks_.size()) blocks_.resize(index + 1);
        blocks_[index].announced = true;   // a delta implies the start, as for text
        const auto& delta = event.at("delta");
        const std::string delta_type = StringOr(delta, "type");

        if (delta_type == "text_delta") {
            std::string text = StringOr(delta, "text");
            Accumulate(accumulated_bytes_, text.size());
            blocks_[index].text += text;
            if (sink && !sink(llm::TextDeltaEvent{static_cast<int>(index), text})) return false;
        } else if (delta_type == "input_json_delta") {
            std::string partial = StringOr(delta, "partial_json");
            Accumulate(accumulated_bytes_, partial.size());
            blocks_[index].input_json += partial;
            if (sink && !sink(llm::ToolUseInputDeltaEvent{static_cast<int>(index), partial})) {
                return false;
            }
        } else if (delta_type == "thinking_delta") {
            std::string text = StringOr(delta, "thinking");
            Accumulate(accumulated_bytes_, text.size());
            blocks_[index].text += text;
            if (sink && !sink(llm::ThinkingDeltaEvent{static_cast<int>(index), text})) return false;
        } else if (delta_type == "signature_delta") {
            // The thinking block's replay signature, delivered as fragments
            // like every other delta -- concatenated, never overwritten.
            // Counted against the same budget as content: it rides the
            // same attacker-influenced channel and unbounded accumulation is
            // unbounded accumulation.
            std::string signature = StringOr(delta, "signature");
            Accumulate(accumulated_bytes_, signature.size());
            if (!blocks_[index].signature) blocks_[index].signature = std::string{};
            *blocks_[index].signature += signature;
        }
        return true;
    }

    if (type == "content_block_stop") {
        const std::size_t index = CheckedBlockIndex(IndexOr(event, "index"));
        // A stop for a block never announced (or a hole a sparse index left)
        // names nothing the sink saw start: no stop for it either.
        if (index >= blocks_.size() || !blocks_[index].announced) return true;
        return StopBlock(index, sink);
    }

    if (type == "message_delta") {
        if (event.contains("delta")) {
            const auto& delta = event.at("delta");
            if (delta.contains("stop_reason") && !delta.at("stop_reason").is_null()) {
                stop_reason_ = MapStopReason(delta.at("stop_reason").get<std::string>());
                // Some servers never send content_block_stop and end the
                // message directly. The sink must not keep dangling open
                // blocks past the end-of-message signal, so emit the missing
                // stops BEFORE MessageDeltaEvent (blocks close, then the
                // message ends -- the same order a well-formed stream uses).
                if (!EmitStopsForOpenBlocks(sink)) return false;
                completed_ = true;
                if (sink && !sink(llm::MessageDeltaEvent{stop_reason_})) return false;
            }
        }
        if (event.contains("usage") && !event.at("usage").is_null()) {
            // Anthropic reports output_tokens (and, on some backends, revised
            // cache figures) here; SafeTokenCount-guarded fields that are
            // absent leave the message_start value in place rather than
            // zeroing it -- ParseUsage always returns a full Usage, so merge
            // field-by-field instead of overwriting wholesale.
            const llm::Usage delta_usage = ParseUsage(event.at("usage"));
            if (delta_usage.output_tokens > 0) usage_.output_tokens = delta_usage.output_tokens;
            if (delta_usage.input_tokens > 0) usage_.input_tokens = delta_usage.input_tokens;
            if (delta_usage.cache_read_input_tokens > 0) {
                usage_.cache_read_input_tokens = delta_usage.cache_read_input_tokens;
            }
            if (delta_usage.cache_creation_input_tokens > 0) {
                usage_.cache_creation_input_tokens = delta_usage.cache_creation_input_tokens;
            }
            if (sink && !sink(llm::UsageEvent{usage_})) return false;
        }
        return true;
    }

    if (type == "message_stop") {
        completed_ = true;
        // Blocks close before the message ends, here as on message_delta: a
        // stream that skipped both content_block_stop and the stop_reason
        // otherwise sent its stops after MessageStop (CloseOpenBlocks).
        if (!EmitStopsForOpenBlocks(sink)) return false;
        if (sink && !sink(llm::MessageStopEvent{})) return false;
        return true;
    }

    // "ping" (keep-alive) and any future/unrecognized event type: no-op,
    // forward-compatible rather than a parse failure.
    return true;
}

bool AnthropicStreamReassembler::StopBlock(std::size_t index, const llm::StreamEventSink& sink) {
    // A repeated stop (a duplicate frame, or one after EmitStopsForOpenBlocks)
    // still reaches the sink as before, but the start's input goes once.
    if (index < blocks_.size() && !blocks_[index].stopped) {
        Block& block = blocks_[index];
        block.stopped = true;
        // A tool input carried on the start is the block's input only when
        // none streamed (Finalize): known now, and given to the sink as the
        // delta it would otherwise never see.
        if (block.kind == Block::Kind::ToolUse && block.input_json.empty() &&
            !block.start_input.empty() && sink &&
            !sink(llm::ToolUseInputDeltaEvent{static_cast<int>(index), block.start_input})) {
            return false;
        }
    }
    return !sink || sink(llm::ContentBlockStopEvent{static_cast<int>(index)});
}

bool AnthropicStreamReassembler::EmitStopsForOpenBlocks(const llm::StreamEventSink& sink) {
    for (std::size_t i = 0; i < blocks_.size(); ++i) {
        // A hole a sparse index left was never announced: no stop for it.
        if (blocks_[i].announced && !blocks_[i].stopped && !StopBlock(i, sink)) return false;
    }
    return true;
}

void AnthropicStreamReassembler::CloseOpenBlocks(const llm::StreamEventSink& sink) {
    // Idempotent against the message_delta path via each block's stopped
    // flag. No "finished" guard: message_stop set one before its stops, so a
    // sink refusing one there left the rest open for good. Nothing follows
    // the stops here, so a sink that refuses one needs no answer.
    (void)EmitStopsForOpenBlocks(sink);
}

llm::ChatResponse AnthropicStreamReassembler::Finalize(bool tolerate_malformed_tool_calls) const {
    llm::ChatResponse response;
    response.id = id_;
    response.model = model_;
    response.stop_reason = stop_reason_;
    response.usage = usage_;

    for (const auto& block : blocks_) {
        if (block.kind == Block::Kind::Text) {
            if (!block.text.empty()) response.content.push_back(llm::TextBlock{block.text});
        } else if (block.kind == Block::Kind::ToolUse) {
            if (block.id.empty() || block.name.empty()) continue;   // never fully arrived; drop, see below
            llm::ToolUseBlock tool_use;
            tool_use.id = block.id;
            tool_use.name = block.name;
            // Input that is not valid JSON (cut by max_tokens, or written
            // broken) or nests past the depth limit keeps the call, marked,
            // for the loop to answer with an error -- same posture as
            // provider-openai.
            llm::ParseToolArguments(tool_use,
                                    block.input_json.empty() ? block.start_input : block.input_json);
            // Cancellation tolerance: a stream the SINK cut mid-arguments
            // reports Cancelled, and the truncated call carries no decision
            // the transcript needs; dropping it orphans nothing (no
            // tool_use lands in history for it).
            if (tool_use.malformed_input && tolerate_malformed_tool_calls) continue;
            response.content.push_back(std::move(tool_use));
        } else if (block.kind == Block::Kind::Thinking) {
            // Thinking is captured faithfully -- signed blocks with their
            // signature, redacted blocks with their data blob, unsigned
            // blocks with neither. Filtering happens at REPLAY time (the
            // request builder drops what the API cannot accept), so unsigned
            // thinking still reaches the transcript and the client's
            // scrollback even though it can never be resent.
            if (block.redacted_data) {
                response.content.push_back(RedactedThinking(*block.redacted_data));
            } else {
                response.content.push_back(SignedThinking(block.text, block.signature));
            }
        }
    }
    return response;
}

}  // namespace minimal::provider_anthropic

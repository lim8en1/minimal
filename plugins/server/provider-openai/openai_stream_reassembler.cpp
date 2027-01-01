#include "openai_stream_reassembler.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

#include <nlohmann/json.hpp>

#include "openai_error_mapping.hpp"
#include "openai_response.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/common/units.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/llm/tool_arguments.hpp"

namespace minimal::provider_openai {
namespace {

// The total content one stream may accumulate -- text plus tool-call argument
// fragments. The SSE parser's 1 MiB caps bound individual LINES; nothing used
// to bound the TOTAL, so a server dripping one small frame just under every
// idle timeout grew these strings at its drip rate forever while the session
// worker hung (llm::kMaxStreamContentBytes).

void Accumulate(std::size_t& total, std::size_t bytes) {
    total += bytes;
    if (total > llm::kMaxStreamContentBytes) {
        throw OpenAiParseError("stream content exceeded " + std::to_string(llm::kMaxStreamContentBytes) +
                         " bytes; refusing to accumulate more");
    }
}

// tool_calls[].index comes straight off the wire, so it is
// attacker-influenced. A new Block is pushed for every unseen index with no
// bound of its own -- unlike delta CONTENT, which Accumulate() meters, the
// Block vector itself is not content, so a stream of bare
// {"tool_calls":[{"index":N}]} frames (no arguments fragment to advance the
// content budget) grew blocks_ and tool_call_indices_ by one entry per frame,
// unbounded. Same reasoning and same ceiling as provider-anthropic's
// CheckedBlockIndex (anthropic_stream_reassembler.cpp) -- no real response
// approaches this many tool calls, so anything at or beyond it is a
// malformed stream, reported on the same OpenAiParseError channel as bad
// frame JSON.

std::string_view TrimTrailing(std::string_view s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

}  // namespace

bool OpenAiStreamReassembler::FeedFrame(std::string_view data, const llm::StreamEventSink& sink) {
    // Trailing whitespace survives the parser's single-leading-space strip, and
    // "[DONE] " then died the whole stream as a parse error at the final frame.
    if (TrimTrailing(data) == "[DONE]") {
        completed_ = true;
        // [DONE] with no finish_reason before it (some gateways never send
        // one): the stream is over, so it ends here as it would have --
        // blocks closed and a stop reason given. Left Unknown, it read as
        // complete while the loop dropped its tool calls (a tool round needs
        // ToolUse) and the final-round reminder (which needs EndTurn) never
        // fired. The calls the stream announced are the only evidence.
        if (!finished_) {
            const bool any_call = std::any_of(blocks_.begin(), blocks_.end(), [](const Block& block) {
                return block.kind == Block::Kind::ToolCall && block.started;
            });
            // A refusal streamed in place of content ends as one, as with
            // a "stop" finish_reason.
            const llm::StopReason ended = any_call  ? llm::StopReason::ToolUse
                                          : refused_ ? llm::StopReason::Refusal
                                                     : llm::StopReason::EndTurn;
            if (!Finish(ended, sink)) {
                return false;
            }
        }
        return EndMessage(sink);
    }

    nlohmann::json chunk;
    try {
        if (!llm::JsonDepthWithinLimit(data)) {
            throw OpenAiParseError("stream chunk exceeds the JSON nesting limit");
        }
        chunk = nlohmann::json::parse(data);
    } catch (const nlohmann::json::exception& error) {
        throw OpenAiParseError(std::string("malformed stream chunk: ") + error.what());
    }

    // A failure reported as an ordinary chunk -- {"error": {...}}, perhaps
    // beside a choice whose finish_reason is "error" -- is the same thing as
    // an `event: error` frame and classified the same way. Ignored, the turn
    // ended looking like a normal completion. Checked before anything else
    // reads the chunk, so an error as the first frame starts no message.
    if (CarriesError(chunk)) throw ClassifyInBandError(chunk, dialect_);
    if (chunk.contains("choices") && chunk.at("choices").is_array() && !chunk.at("choices").empty() &&
        IsErrorFinishReason(chunk.at("choices").at(0))) {
        throw FinishReasonError();
    }

    if (!message_started_) {
        // value() on a key that is present-but-null throws type_error -- only
        // absence takes the default. A proxy sending `"id": null` killed the
        // turn as a ParseError; the streaming path guards (here and at
        // finish_reason/usage), the non-streaming one did not -- until the
        // guards were swept to both.
        const auto string_or = [](const nlohmann::json& json,
                                  const char* key) -> std::string {
            if (!json.contains(key) || json.at(key).is_null()) return {};
            return json.at(key).get<std::string>();
        };
        id_ = string_or(chunk, "id");
        model_ = string_or(chunk, "model");
        message_started_ = true;
        if (sink && !sink(llm::MessageStartEvent{id_, model_})) return false;
    }

    // Once the message ended (finish_reason) its blocks are closed and its
    // MessageDelta sent: a later chunk's content would land in closed blocks
    // or open new ones behind the end. Only its usage still counts.
    if (!finished_ && chunk.contains("choices") && !chunk.at("choices").empty()) {
        const auto& choice = chunk.at("choices").at(0);
        // Read in place: a copy of every delta was an allocation per frame.
        static const nlohmann::json kNoDelta = nlohmann::json::object();
        const auto found_delta = choice.find("delta");
        const nlohmann::json& delta = found_delta != choice.end() ? *found_delta : kNoDelta;

        // Reasoning deltas, in the dialect's spelling (ReadReasoning):
        // `reasoning_content` or `reasoning` unless the platform says
        // otherwise; present-but-null is tolerated like every other delta
        // field.
        // Captured as a Thinking block so the transcript and TUI get the same
        // treatment provider-anthropic gives thinking.
        ext::provider_openai::ReasoningPiece piece =
            delta.is_object() ? ReadReasoning(delta, dialect_) : ext::provider_openai::ReasoningPiece{};
        const std::string& reasoning = piece.text;
        if (!reasoning.empty()) {
            // Same open-a-new-block rule as text after tool calls: reasoning
            // -> text -> reasoning must stay three blocks in arrival order,
            // not fuse into one.
            if (blocks_.empty() || blocks_.back().kind != Block::Kind::Thinking) {
                // Same DoS class llm::kMaxStreamBlocks exists to close for tool_calls: a
                // backend alternating 1-byte content/reasoning_content deltas
                // flips Block::Kind every frame, opening a new Block each
                // time with no delta content large enough to trip
                // Accumulate()'s content budget on its own.
                if (blocks_.size() >= llm::kMaxStreamBlocks) {
                    throw OpenAiParseError("stream opened an implausible number of content blocks");
                }
                blocks_.push_back(Block{Block::Kind::Thinking, {}, {}, {}, {}, false, false});
                // Data that came while no stretch was open (ahead of it, or
                // after text or a call) belongs to this one.
                blocks_.back().reasoning_data = std::move(pending_reasoning_data_);
                pending_reasoning_data_.clear();
            }
            Accumulate(accumulated_bytes_, reasoning.size());
            blocks_.back().text += reasoning;
        }
        // What the platform sends beside the text (Dialect::ReadReasoning):
        // kept with the thinking stretch it came with, for the replay. A
        // remote's bytes like any delta, so metered by the same budget.
        if (!piece.data.is_null()) {
            Accumulate(accumulated_bytes_,
                       piece.data.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).size());
            if (!blocks_.empty() && blocks_.back().kind == Block::Kind::Thinking) {
                blocks_.back().reasoning_data.push_back(std::move(piece.data));
            } else {
                if (pending_reasoning_data_.empty()) pending_reasoning_at_ = blocks_.size();
                pending_reasoning_data_.push_back(std::move(piece.data));
            }
        }
        if (!reasoning.empty()) {
            const int block_index = static_cast<int>(blocks_.size()) - 1;
            if (sink && !sink(llm::ThinkingDeltaEvent{block_index, reasoning})) return false;
        }

        // Text, and OpenAI's refusal: streamed as `delta.refusal` fragments
        // in place of content, the finish_reason a plain "stop". Shown and
        // kept as text -- dropped, a refusal was an empty successful turn.
        const auto text_fragment = [&](const char* key) -> std::string {
            if (delta.contains(key) && delta.at(key).is_string()) return delta.at(key).get<std::string>();
            if (delta.contains(key) && !delta.at(key).is_null()) {
                return delta.at(key).get<std::string>();  // throws: a malformed chunk
            }
            return {};
        };
        for (const char* key : {"content", "refusal"}) {
            std::string text = text_fragment(key);
            // An empty delta carries nothing: opening (or appending to) a
            // block for it produced a phantom empty TextBlock in the response,
            // unlike anthropic's !text.empty() guard.
            if (text.empty()) continue;
            if (std::string_view(key) == "refusal") refused_ = true;
            // Text arriving AFTER tool calls started opens a NEW text block
            // instead of appending to the first: the single text_block_index_
            // reordered content on backends that narrate between calls, and
            // re-emitted a TextDelta for a block the client had already seen
            // closed. The unified model carries multi-block content natively.
            if (!text_block_index_ || blocks_.back().kind != Block::Kind::Text) {
                if (blocks_.size() >= llm::kMaxStreamBlocks) {
                    throw OpenAiParseError(
                        "stream opened an implausible number of content blocks");
                }
                text_block_index_ = blocks_.size();
                blocks_.push_back(Block{Block::Kind::Text, {}, {}, {}, {}, false, false});
            }
            Accumulate(accumulated_bytes_, text.size());
            blocks_[*text_block_index_].text += text;
            if (sink && !sink(llm::TextDeltaEvent{static_cast<int>(*text_block_index_), text}))
                return false;
        }

        if (delta.contains("tool_calls") && delta.at("tool_calls").is_array()) {
            for (const auto& tool_call_delta : delta.at("tool_calls")) {
                // Present-but-NULL fields must be tolerated exactly like
                // absent ones: a proxy emitting `"index": null` (or null
                // id/name/arguments) is a keepalive-shaped quirk, not a
                // malformed chunk -- and the resulting ParseError is
                // NON-retryable, so null-tolerance here is the difference
                // between a dropped keepalive and a failed turn.
                int openai_index = 0;
                // An integer in int's range only: get<int>() on a float or a
                // huge count truncated it onto another call's index.
                if (tool_call_delta.contains("index") && tool_call_delta.at("index").is_number()) {
                    const auto& index = tool_call_delta.at("index");
                    if (!index.is_number_integer() ||
                        (index.is_number_unsigned()
                             ? index.get<std::uint64_t>() >
                                   static_cast<std::uint64_t>(std::numeric_limits<int>::max())
                             : index.get<std::int64_t>() < 0 ||
                                   index.get<std::int64_t>() > std::numeric_limits<int>::max())) {
                        throw OpenAiParseError("a tool call's index is not a valid integer");
                    }
                    openai_index = index.get<int>();
                }
                std::optional<std::string> id;
                // An empty id is no id: taken, it blanked the call's real
                // one (and the call was dropped at Finalize).
                if (tool_call_delta.contains("id") && tool_call_delta.at("id").is_string() &&
                    !tool_call_delta.at("id").get_ref<const std::string&>().empty()) {
                    id = tool_call_delta.at("id").get<std::string>();
                }
                auto it = tool_call_indices_.find(openai_index);
                if (it == tool_call_indices_.end()) {
                    it = tool_call_indices_.emplace(openai_index, OpenToolCallBlock(openai_index)).first;
                } else if (id && !id->empty() && !blocks_[it->second].id.empty() &&
                           blocks_[it->second].id != *id) {
                    // Another call under a reused (or omitted, so 0) index: a
                    // backend numbering every call 0. Merged, it overwrote the
                    // open call's id and name and joined two argument strings
                    // into one invalid document; it is its own call.
                    it->second = OpenToolCallBlock(openai_index);
                }
                const nlohmann::json no_function = nlohmann::json::object();
                const auto& function = tool_call_delta.contains("function") &&
                                               tool_call_delta.at("function").is_object()
                                           ? tool_call_delta.at("function")
                                           : no_function;
                if (!ApplyToolCallDelta(it->second, id, function, sink)) return false;
            }
        }

        // The legacy single-call shape, `delta.function_call` {name,
        // arguments}: one call per response and no id on the wire, so one
        // is made up when the call opens.
        if (delta.contains("function_call") && delta.at("function_call").is_object()) {
            std::optional<std::string> id;
            if (!function_call_block_) {
                function_call_block_ = OpenToolCallBlock(-1);
                id = SynthesizedCallId(id_, 0);
            }
            if (!ApplyToolCallDelta(*function_call_block_, id, delta.at("function_call"), sink)) {
                return false;
            }
        }

        if (!finished_ && choice.contains("finish_reason") && !choice.at("finish_reason").is_null()) {
            llm::StopReason stop_reason = MapFinishReason(choice.at("finish_reason").get<std::string>());
            if (refused_ && stop_reason == llm::StopReason::EndTurn) stop_reason = llm::StopReason::Refusal;
            if (!Finish(stop_reason, sink)) return false;
        }
    }

    if (chunk.contains("usage") && !chunk.at("usage").is_null()) {
        usage_ = ParseUsage(chunk.at("usage"), dialect_);
        if (sink && !sink(llm::UsageEvent{usage_})) return false;
    }

    return true;
}

std::size_t OpenAiStreamReassembler::OpenToolCallBlock(int openai_index) {
    // tool_calls[].index is attacker-influenced -- see the note above
    // TrimTrailing.
    if (blocks_.size() >= llm::kMaxStreamBlocks) {
        throw OpenAiParseError("stream event named an implausible tool_call index (" +
                               std::to_string(openai_index) + ")");
    }
    blocks_.push_back(Block{Block::Kind::ToolCall, {}, {}, {}, {}, false, false});
    return blocks_.size() - 1;
}

bool OpenAiStreamReassembler::ApplyToolCallDelta(std::size_t block_index,
                                                 const std::optional<std::string>& id,
                                                 const nlohmann::json& function,
                                                 const llm::StreamEventSink& sink) {
    Block& block = blocks_[block_index];
    if (id) block.id = *id;
    std::string arguments_fragment;
    // The first non-empty name is the call's: a later empty one blanked it
    // (and Finalize dropped the call the sink was told had started), and a
    // changed one would contradict the ToolUseStartEvent already sent.
    if (function.contains("name") && function.at("name").is_string() && block.name.empty()) {
        block.name = function.at("name").get<std::string>();
    }
    if (function.contains("arguments") && function.at("arguments").is_string()) {
        arguments_fragment = function.at("arguments").get<std::string>();
        Accumulate(accumulated_bytes_, arguments_fragment.size());
        block.arguments_json += arguments_fragment;
    }

    const bool just_started = !block.started && !block.id.empty() && !block.name.empty();
    if (just_started) {
        block.started = true;
        if (sink && !sink(llm::ToolUseStartEvent{static_cast<int>(block_index), block.id, block.name}))
            return false;
    }
    if (block.started) {
        // Fragments that arrived BEFORE the startable delta had no block to
        // attach to; at the start the whole arguments text so far (theirs
        // and this delta's) goes as one delta, so the streamed tool input is
        // complete.
        const std::string& to_emit = just_started ? block.arguments_json : arguments_fragment;
        if (!to_emit.empty() && sink &&
            !sink(llm::ToolUseInputDeltaEvent{static_cast<int>(block_index), to_emit}))
            return false;
    }
    return true;
}

bool OpenAiStreamReassembler::Finish(llm::StopReason stop_reason, const llm::StreamEventSink& sink) {
    finished_ = true;
    completed_ = true;
    stop_reason_ = stop_reason;
    if (!CloseBlocks(sink)) return false;
    return !sink || sink(llm::MessageDeltaEvent{stop_reason_});
}

bool OpenAiStreamReassembler::CloseBlocks(const llm::StreamEventSink& sink) {
    for (std::size_t i = 0; i < blocks_.size(); ++i) {
        Block& block = blocks_[i];
        // Thinking and Text blocks open only on a non-empty fragment, so
        // they are always closable content; a call is announced once started.
        const bool announced = block.kind != Block::Kind::ToolCall || block.started;
        if (!announced || block.closed) continue;
        // Marked BEFORE the sink sees it: a sink that cancels on this event
        // has still been told, and the next close resumes after it.
        block.closed = true;
        if (sink && !sink(llm::ContentBlockStopEvent{static_cast<int>(i)})) return false;
    }
    return true;
}

bool OpenAiStreamReassembler::EndMessage(const llm::StreamEventSink& sink) {
    if (!completed_ || message_stopped_) return true;
    message_stopped_ = true;
    return !sink || sink(llm::MessageStopEvent{});
}

bool OpenAiStreamReassembler::CloseOpenBlocks(const llm::StreamEventSink& sink) {
    // A stream that ended without a finish_reason -- an idle timeout, a dropped
    // connection, a sink that cancelled -- left every block it had announced
    // permanently open: the client saw MessageStart and TextDelta/ToolUseStart
    // and never the matching ContentBlockStop. That is the same failure the
    // tool-lifecycle rule already names ("a client that showed a tool as started
    // must always see it finish"), applied to content blocks.
    //
    // Idempotent per block, so a normal stream closes each exactly once -- and
    // a sink that cancelled partway through the finish_reason path's closes
    // still gets the rest here.
    finished_ = true;
    return CloseBlocks(sink);
}

llm::ChatResponse OpenAiStreamReassembler::Finalize(bool tolerate_malformed_tool_calls) const {
    llm::ChatResponse response;
    response.id = id_;
    response.model = model_;
    response.stop_reason = stop_reason_;
    response.usage = usage_;

    // Reasoning data no thinking stretch followed joins the last one, or --
    // when no stretch came at all (encrypted reasoning: data, never text) --
    // is a block of its own where it arrived: after every block already
    // streamed then, so a block the sink saw at index N is never pushed back
    // behind it. Data ahead of everything is first, where reasoning goes.
    std::optional<std::size_t> last_thinking;
    for (std::size_t i = 0; i < blocks_.size(); ++i) {
        if (blocks_[i].kind == Block::Kind::Thinking) last_thinking = i;
    }
    const auto thinking_block = [&](std::string text, std::vector<nlohmann::json> pieces) {
        llm::ThinkingBlock thinking{std::move(text)};
        thinking.producer = producer_;
        if (!pieces.empty()) thinking.provider_data = dialect_.FoldReasoningData(pieces);
        return thinking;
    };
    std::optional<llm::ThinkingBlock> orphan;
    if (!last_thinking && !pending_reasoning_data_.empty()) {
        orphan = thinking_block("", pending_reasoning_data_);
        if (!orphan->provider_data) orphan.reset();
    }

    for (std::size_t i = 0; i < blocks_.size(); ++i) {
        if (orphan && i == pending_reasoning_at_) {
            response.content.push_back(std::move(*orphan));
            orphan.reset();
        }
        const Block& block = blocks_[i];
        if (block.kind == Block::Kind::Text) {
            // Same guard anthropic's Finalize has: no phantom empty TextBlock
            // in the response even if one slipped past the delta-side filter.
            if (!block.text.empty()) response.content.push_back(llm::TextBlock{block.text});
        } else if (block.kind == Block::Kind::Thinking) {
            // Unsigned by construction: chat-completions carries no signature.
            // Stamped with the model that wrote it: the request builder
            // replays it to that model only.
            std::vector<nlohmann::json> pieces = block.reasoning_data;
            if (last_thinking == i) {
                pieces.insert(pieces.end(), pending_reasoning_data_.begin(),
                              pending_reasoning_data_.end());
            }
            auto thinking = thinking_block(block.text, std::move(pieces));
            if (!thinking.text.empty() || thinking.provider_data) {
                response.content.push_back(std::move(thinking));
            }
        } else {
            // A tool call whose id or name never arrived cannot be run: it
            // reached ToolExecutor as `unknown tool: ` -- an error attributed to
            // a call the model believes it made, which is more confusing than
            // the call simply not being there. Dropping it leaves no tool_use in
            // history, so nothing is orphaned either; the loop already handles a
            // ToolUse stop reason with no blocks. Reachable whenever a stream is
            // cut mid-tool-call, which is exactly when Finalize runs.
            if (block.id.empty() || block.name.empty()) continue;
            llm::ToolUseBlock tool_use;
            tool_use.id = block.id;
            tool_use.name = block.name;
            // Arguments that are not valid JSON (cut by the output limit,
            // or written broken) or that nest past the depth limit keep the
            // call, marked: the loop answers it with an error the model can
            // act on, instead of the whole response failing as a parse error
            // no retry fixes.
            llm::ParseToolArguments(tool_use, block.arguments_json);
            // Cancellation tolerance: a stream the SINK cut (the user hit
            // cancel while tool-call arguments were mid-JSON) must report
            // Cancelled, and the truncated call carries no decision the
            // transcript needs -- there is no next round to answer it in.
            // Same posture as the empty-id drop above.
            if (tool_use.malformed_input && tolerate_malformed_tool_calls) continue;
            response.content.push_back(std::move(tool_use));
        }
    }
    if (orphan) response.content.push_back(std::move(*orphan));
    return response;
}

}  // namespace minimal::provider_openai

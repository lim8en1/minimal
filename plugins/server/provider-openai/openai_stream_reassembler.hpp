#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/chat.hpp"
#include "minimal/llm/stream_event.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// Per-call state machine -- exactly one instance per StreamComplete() call,
// never reused across calls (LlmProvider's "no mutable state across calls"
// contract). Fed the `data` payload of every SseFrame SseParser produces for
// the call, including the literal "[DONE]" frame. Absorbs OpenAI's flatter,
// tool_calls[].index-keyed chunk shape and emits StreamEvents at Anthropic's
// granularity, while separately accumulating enough state to hand back a full
// ChatResponse from Finalize().
class OpenAiStreamReassembler {
public:
    // `dialect` reads what the platform spells its own way (reasoning,
    // usage, error detail); it outlives the call. `producer` (the request's
    // wire model) is stamped on the reasoning the stream carries
    // (llm::ThinkingBlock::producer).
    explicit OpenAiStreamReassembler(const Dialect& dialect = GenericDialect(),
                                     std::string producer = "")
        : dialect_(dialect), producer_(std::move(producer)) {}

    // Returns false the instant `sink` returns false -- the caller must stop
    // feeding further frames immediately and treat the call as cancelled.
    // Throws OpenAiParseError on malformed chunk JSON, and a classified
    // llm::LlmError on a chunk that reports a failure in band (an `error`
    // member, finish_reason "error").
    bool FeedFrame(std::string_view data, const llm::StreamEventSink& sink);

    // Emits ContentBlockStop for every announced block not yet closed, for a
    // stream that ended without a finish_reason (idle timeout, dropped
    // connection, cancelled sink). Idempotent per block with the
    // finish_reason path. False when the sink refused a stop: its cancel.
    bool CloseOpenBlocks(const llm::StreamEventSink& sink);

    // Emits MessageStopEvent once for a completed stream: [DONE] sends it,
    // and a stream that gave its finish_reason but closed without [DONE]
    // (which the provider accepts as whole) gets it from here. False when
    // the sink refused it.
    bool EndMessage(const llm::StreamEventSink& sink);

    // Callable at any point (after "[DONE]", after frames run out, or after
    // FeedFrame returned false) to get the response assembled so far. A
    // tool call whose accumulated `arguments` string isn't valid JSON is kept
    // and marked (llm::ToolUseBlock::malformed_input) for the loop to answer
    // with an error -- unless tolerate_malformed_tool_calls, the CANCELLATION
    // mode: a user cancel landing mid-arguments is reported as Cancelled, and
    // the truncated call is dropped the way a call whose id never arrived is
    // (there is no tool_use in history to answer, so nothing is orphaned;
    // complete calls are kept).
    llm::ChatResponse Finalize(bool tolerate_malformed_tool_calls = false) const;

    bool completed() const { return completed_; }

private:
    struct Block {
        enum class Kind { Text, ToolCall, Thinking } kind;
        std::string text{};                     // Kind::Text, Kind::Thinking
        // Kind::ToolCall. Fragments that arrive before id+name make the call
        // startable accumulate into arguments_json too; the sink only sees
        // ToolUseInputDelta after ToolUseStart, so the start flushes it whole.
        std::string id, name, arguments_json;
        bool started = false;                          // Kind::ToolCall: ToolUseStartEvent already emitted
        bool closed = false;                           // ContentBlockStopEvent already emitted
        std::vector<nlohmann::json> reasoning_data{};  // Kind::Thinking: the dialect's data pieces
    };

    // A new ToolCall block (bounded by llm::kMaxStreamBlocks); its index.
    std::size_t OpenToolCallBlock(int openai_index);
    // One delta of a call -- `function` is {name?, arguments?}, the same in
    // tool_calls[] and the legacy function_call. False when the sink cancels.
    bool ApplyToolCallDelta(std::size_t block_index, const std::optional<std::string>& id,
                            const nlohmann::json& function, const llm::StreamEventSink& sink);
    // The message's end: blocks closed, stop reason set and announced.
    bool Finish(llm::StopReason stop_reason, const llm::StreamEventSink& sink);
    bool CloseBlocks(const llm::StreamEventSink& sink);

    const Dialect& dialect_;
    std::string producer_;
    // Reasoning data that arrived while no thinking block was the last one:
    // it joins the next one that opens, else the last one, else is a block of
    // its own (Finalize).
    std::vector<nlohmann::json> pending_reasoning_data_;
    // blocks_.size() when the first pending piece arrived: where a block of
    // its own goes, after every block already streamed then.
    std::size_t pending_reasoning_at_ = 0;
    bool message_started_ = false;
    bool finished_ = false;   // the message ended (finish_reason, [DONE] or a close) -- no further MessageDeltaEvent
    bool completed_ = false;  // finish_reason OR [DONE]: the stream owes nothing
    bool message_stopped_ = false;  // MessageStopEvent sent (EndMessage)
    std::string id_, model_;
    std::vector<Block> blocks_;                    // insertion order == first-seen order
    std::optional<std::size_t> text_block_index_;
    std::map<int, std::size_t> tool_call_indices_;  // OpenAI tool_calls[].index -> blocks_ index
    std::optional<std::size_t> function_call_block_;  // the legacy delta.function_call's block
    bool refused_ = false;  // delta.refusal text arrived: a "stop" is a Refusal
    std::size_t accumulated_bytes_ = 0;  // text + arguments content, capped -- see llm::kMaxStreamContentBytes
    llm::StopReason stop_reason_ = llm::StopReason::Unknown;
    llm::Usage usage_;
};

}  // namespace minimal::provider_openai

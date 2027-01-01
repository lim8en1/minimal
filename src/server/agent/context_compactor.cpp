#include "minimal/agent/context_compactor.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <variant>

#include "minimal/common/logger.hpp"
#include "minimal/llm/chat.hpp"

namespace minimal::agent {

llm::ChatRequest BuildSummarizerRequest(std::span<const llm::Message> history,
                                        const CompactionRequest& params,
                                        std::string instruction,
                                        std::vector<llm::Message>& storage) {
    // A copy, once per compaction: the span contract (chat.hpp) needs one
    // contiguous range, and the appended instruction cannot go into the
    // loop's own history_. Byte-identical to what the main loop sent, so the
    // provider's prefix cache covers everything before the instruction.
    storage.assign(history.begin(), history.end());
    storage.push_back(llm::Message{llm::Role::User, {llm::TextBlock{std::move(instruction)}}});

    llm::ChatRequest request;
    request.system = params.system;
    request.tools = params.tools;
    request.messages = storage;
    request.model = std::string(params.model_name);
    request.stream = true;
    // The preset's, not defaults. A summarization call running with different
    // sampling than the conversation it summarizes is a silent inconsistency
    // -- and a cache miss -- and an absent max_tokens is worse than
    // inconsistent -- see the header.
    request.parameters = params.parameters;
    request.max_tokens = params.max_tokens;
    // Same routing key as the conversation being summarized -- whether the
    // call is served by the session's own provider or compaction.compaction_model, emission
    // is decided by the parameters riding this request (see chat.hpp).
    request.session_id = params.session_id;
    request.should_abort = params.is_cancelled;
    return request;
}

std::optional<CompactionResult> compact_messages(
    std::span<const llm::Message> messages_to_compact, llm::LlmProvider& provider,
    const CompactionRequest& params) {
    const common::Logger& logger = params.logger ? *params.logger : common::DefaultLogger();
    // Same "session <id>: " shape the agent loop's adjacent compaction lines
    // use, so the two interleaved in one log file read as one stream.
    const std::string where = params.session_label.empty()
                                  ? std::string{}
                                  : "session " + std::string(params.session_label) + ": ";

    // No prompt, no compaction: a summarization request with no instructions would
    // burn tokens to produce garbage. An empty prompt means prompts/compression.md
    // is missing from the config dir.
    if (IsBlank(params.compression_prompt)) {
        logger.error("{}compaction skipped: no compression prompt configured", where);
        return std::nullopt;
    }

    std::vector<llm::Message> storage;
    const llm::ChatRequest request = BuildSummarizerRequest(
        messages_to_compact, params, std::string(params.compression_prompt), storage);

    llm::ChatResponse response;
    try {
        // StreamComplete rather than Complete so the sink can abort on
        // cancellation: a summarization call over half of a 512k-token context
        // must not stall a CancelTurn until request_timeout. The sink swallows
        // events -- the summary is internal and never reaches the client as
        // stream traffic -- and polls the cancel flag instead.
        response = provider.StreamComplete(request, [&params](const llm::StreamEvent&) {
            return !params.is_cancelled || !params.is_cancelled();
        });
    } catch (const llm::LlmError& error) {
        // The trigger is still armed: occupancy did not drop, so the next turn
        // retries. Logging and moving on is the whole policy -- a broken
        // summarizer must never take the transcript down with it.
        logger.warn("{}compaction failed (will retry next turn): {}", where, error.what());
        return std::nullopt;
    }
    // Billed now, whatever the summary turns out to be.
    if (params.on_usage) params.on_usage(response.usage);

    if (response.stop_reason == llm::StopReason::Cancelled) {
        return std::nullopt;
    }

    // A summary that hit the output cap is cut off mid-sentence, and accepting
    // it would permanently replace half the conversation with a fragment whose
    // only other copy is in SQLite where the loop cannot reach it. Same rule the
    // agent loop applies to MaxTokens on a normal turn, for a worse consequence.
    if (response.stop_reason == llm::StopReason::MaxTokens) {
        logger.error(
            "{}compaction produced a truncated summary (hit max_tokens); skipping -- raise "
            "max_tokens for this provider or shorten the compaction prompt",
            where);
        return std::nullopt;
    }
    // A filtered or refused reply is no summary either, whatever text it
    // carries (a partial summary, or the refusal itself): folding it in
    // loses the compacted half for good, exactly as a truncated one would.
    if (response.stop_reason == llm::StopReason::ContentFilter ||
        response.stop_reason == llm::StopReason::Refusal) {
        logger.error("{}compaction stopped by {}; skipping", where,
                     response.stop_reason == llm::StopReason::ContentFilter ? "a content filter"
                                                                            : "a refusal");
        return std::nullopt;
    }

    // A reply that calls a tool (the request keeps the tools, for the cache
    // prefix) is a preamble before the call, not a summary: accepting its
    // text would fold the compacted half into a sentence or two.
    const bool calls_tool =
        response.stop_reason == llm::StopReason::ToolUse ||
        std::any_of(response.content.begin(), response.content.end(), [](const auto& block) {
            return std::holds_alternative<llm::ToolUseBlock>(block);
        });
    if (calls_tool) {
        logger.error("{}compaction reply called a tool instead of summarizing; skipping", where);
        return std::nullopt;
    }

    const std::string text = llm::TextOf(response.content);
    if (IsBlank(text)) {
        logger.error("{}compaction produced no usable text; skipping", where);
        return std::nullopt;
    }

    CompactionResult result;
    // User role: the summary stands in for the compacted prefix of the
    // conversation, and a user message is the shape both wire formats accept at
    // the head of a history.
    result.summary_message =
        llm::Message{llm::Role::User, {llm::TextBlock{std::string(kSummaryFraming) + text}}};
    // The WHOLE context, as the caller counted it (0: unknown).
    result.context_tokens_before = params.context_tokens.value_or(0);
    return result;
}

}  // namespace minimal::agent

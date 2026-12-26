#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/json_depth.hpp"
#include "minimal/llm/policy.hpp"

namespace minimal::llm {

enum class Role { User, Assistant };

struct TextBlock {
    std::string text;
};

struct ThinkingBlock {
    std::string text;
    // Populated end-to-end by provider-anthropic from the stream's
    // signature_delta; REQUIRED to replay a thinking block to the API (an
    // unsigned block is dropped at request-build time rather than sent).
    std::optional<std::string> signature;
    // Anthropic's redacted_thinking payload: replayed verbatim, carries no
    // text and no signature. Mutually exclusive with signature by
    // construction (one block kind on the wire).
    std::optional<std::string> redacted_data = std::nullopt;
    // The wire model name of the request that produced the block, stamped by
    // the provider that built it. Reasoning is replayed only to the model
    // that wrote it: after a mid-session model switch the old model's
    // thinking is not the new one's. Empty for blocks stored before it
    // existed, and cleared when the text is edited after the fact (a stream
    // guard's trim), so neither is replayed where the producer decides.
    std::string producer = {};
    // What the producing provider's platform sent beside the text and wants
    // back with it (OpenRouter's reasoning_details, as JSON): opaque to
    // everyone else, read only by the provider and dialect that wrote it.
    std::optional<std::string> provider_data = std::nullopt;
};

struct ToolUseBlock {
    std::string id, name;
    nlohmann::json input;
    // Set by the provider when the call's arguments were not valid JSON (an
    // output limit cut them off, or the model wrote them broken): where the
    // parse stopped, how much arrived, and why (ParseToolArguments) -- or,
    // with input_too_deep, the nesting limit they passed. `input` is then an
    // empty object, which replays on both wire formats. The loop
    // answers such a call with an error result instead of running it, so a
    // broken call costs one round, not the whole response. Live state only:
    // the session store keeps `input` and the answer, which say the same.
    std::optional<std::string> malformed_input = std::nullopt;
    // Set with malformed_input when the arguments nest deeper than
    // kMaxJsonDepth: refused unparsed (the parser recurses once per level),
    // they may well be valid JSON, so the answer asks for flatter arguments
    // rather than valid ones. Live state only, like malformed_input.
    bool input_too_deep = false;
};

// Marks a call whose arguments nest past kMaxJsonDepth, refused unparsed:
// an empty input, input_too_deep, and malformed_input naming the limit.
// ParseToolArguments calls it for arguments that arrive as text; a provider
// whose wire carries them as a JSON value inside the body (Anthropic's
// non-streaming response) calls it for the call its body scan found too deep.
inline void MarkToolInputTooDeep(ToolUseBlock& block) {
    block.input = nlohmann::json::object();
    block.input_too_deep = true;
    block.malformed_input = "more than " + std::to_string(kMaxJsonDepth) +
                            " levels of nested objects and arrays; the limit is " +
                            std::to_string(kMaxJsonDepth);
}

// A tool call's raw arguments into `block.input`: empty text is an empty
// object; text that is not valid JSON, or nests past kMaxJsonDepth, is an
// empty object plus malformed_input. Shared by every provider (with
// MarkToolInputTooDeep where the arguments arrive as a JSON value) so the
// marker reads the same whichever backend produced the call -- and so the
// depth guard keeps the call too: thrown as a ParseError, one over-nested
// call failed the whole turn, its text and its other calls with it.
inline void ParseToolArguments(ToolUseBlock& block, std::string_view arguments) {
    block.input = nlohmann::json::object();
    block.malformed_input.reset();
    block.input_too_deep = false;
    if (arguments.empty()) return;
    if (!JsonDepthWithinLimit(arguments)) {
        MarkToolInputTooDeep(block);
        return;
    }
    try {
        block.input = nlohmann::json::parse(arguments);
    } catch (const nlohmann::json::parse_error& error) {
        // nlohmann's message leads with its own error id and a line/column
        // the byte offset below states better; the reason follows ": ".
        std::string_view reason = error.what();
        if (const auto column = reason.find("column "); column != std::string_view::npos) {
            if (const auto colon = reason.find(": ", column); colon != std::string_view::npos) {
                reason.remove_prefix(colon + 2);
            }
        }
        // `byte` counts from 1 and may point one past the end at a cut.
        const std::size_t at = std::min<std::size_t>(error.byte, arguments.size());
        block.malformed_input = "parsing stopped at byte " + std::to_string(at) + " of " +
                                std::to_string(arguments.size()) + " received: " +
                                std::string(reason);
    }
}

// Tool-result content is deliberately NOT the full recursive ContentBlock: a
// tool_result never itself carries a nested tool_use/tool_result on either the
// Anthropic or OpenAI wire format, so this stays a flat variant rather than
// needing indirection to break the recursion ARCHITECTURE.md's pseudocode implies.
using ToolResultContentBlock = std::variant<TextBlock>;

struct ToolResultBlock {
    std::string tool_use_id;
    std::vector<ToolResultContentBlock> content;
    bool is_error = false;
    // Client-only display payload (tools::ToolResult::display). Providers must
    // NEVER serialize it -- the model sees `content` only.
    nlohmann::json display = nullptr;
    // Client-only one-line description of the call (Tool::Summary), on every
    // result incl. a denied one. Never serialized to a provider either.
    std::string summary = {};
};

using ContentBlock = std::variant<TextBlock, ToolUseBlock, ToolResultBlock, ThinkingBlock>;

struct Message {
    Role role;
    std::vector<ContentBlock> content;
};

struct Usage {
    int input_tokens = 0, output_tokens = 0;
    int cache_read_input_tokens = 0, cache_creation_input_tokens = 0;
};

// Concatenates every TextBlock in a content array, in order. Other block
// kinds (tool use/result, thinking) contribute nothing -- callers that need a
// broader byte count (e.g. token estimation) compute their own, since which
// kinds count is a policy decision this data-model header does not make.
inline std::string TextOf(const std::vector<ContentBlock>& content) {
    std::string out;
    for (const auto& block : content) {
        if (const auto* text = std::get_if<TextBlock>(&block)) out += text->text;
    }
    return out;
}

inline std::string TextOf(const Message& message) { return TextOf(message.content); }

// Late results of non-blocking subagents and background tasks. The spawn call
// was already answered (with its "started" ack), so the finished result can NOT
// ride a second tool_result for the same tool_use_id: the APIs require every
// tool_result to answer a tool_use in the immediately preceding assistant
// message, and reject the request otherwise. It arrives as a plain notification
// instead, tagged so it is never mistaken for something the user typed
// (agent::IsUserTextMessage ignores it: not a rewind target, not a steer, no wake).
inline constexpr std::string_view kTaskResultTag = "<task-result";

// The opening of the notification for `tool_use_id`, up to and including the
// id's closing quote -- what finds a staged one again (InjectionQueue::
// ClaimTaskResult), spelled once so the two cannot drift.
inline std::string TaskResultOpening(const std::string& tool_use_id) {
    return std::string(kTaskResultTag) + " tool_use_id=\"" + tool_use_id + "\"";
}

inline llm::Message MakeTaskResultMessage(const std::string& tool_use_id, bool is_error,
                                          const std::string& text) {
    std::string body = TaskResultOpening(tool_use_id) + " status=\"" +
                       (is_error ? "error" : "ok") + "\">\n" + text + "\n</task-result>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

// The last round of a bounded loop (a subagent's `steps`). Stopping after the
// final tool round instead would end the turn on tool results with no answer,
// and every finding the loop had made would be lost; this round runs with
// tools disabled and this notice, so the budget ends in a report. Tagged, like
// a task result, so it is never mistaken for something the user typed.
inline constexpr std::string_view kFinalRoundTag = "<final-round>";

// "This turn's": the notice stays in the history, and a resumed session's next
// turn has a fresh budget -- worded as the session's, it read as "no more
// rounds, ever" to the model continuing the task.
//
// `tools_available`: the round keeps its tools, because the preset can only
// answer through one (a node's submit_result) -- then the notice asks for
// that call rather than for prose. "A partial answer is valid" does not
// carry over: the submitting tool's schema may be strict, with no room for
// a gap but an invented value, so the notice names the failure exit instead
// (conditionally -- core does not know the preset grants one).
// `ending_tools`: the offered tools that end the turn, already listed ("`a`
// or `b`"). The round runs only calls to tools that end the turn
// (agent_loop.cpp) and these are the ones the model can see, so the notice
// names them. Empty: none is offered, and no call is refused.
inline llm::Message MakeFinalRoundMessage(bool tools_available = false,
                                          std::string_view ending_tools = {}) {
    std::string body = std::string(kFinalRoundTag);
    if (!tools_available) {
        body += "\nThis turn's tool-round budget is used up: this is its last reply, and tools "
                "are disabled for it. Write your final answer now from what you already "
                "have -- what you found, what you did not get to, and what is "
                "unverified. A partial answer is a valid result; an empty one is not.\n";
    } else {
        body += "\nThis turn's tool-round budget is used up: this is its last round";
        if (!ending_tools.empty()) {
            body += ", and only a call to " + std::string(ending_tools) + " runs in it";
        }
        body += ". Give your final answer now, through the tool that submits it, from what you "
                "already have; where its schema has room for what you did not get to or could "
                "not verify, say so there. Never invent a value to fill it: if what you have "
                "cannot honestly fill the schema, report that the task could not be finished "
                "through the tool for it, if you have one.\n";
    }
    body += "</final-round>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

// A `tool_choice: final` or `required` turn the model ended without a call
// (in prose, or in thinking alone): the turn's contract is that it ends
// through a tool call (the node plugin's submit_result), so one more request
// follows, with this notice and a call required -- on a last round, the
// narrowed second-tier request (agent_loop.cpp). Tagged, like the
// final-round notice, so it is never mistaken for something the user typed.
inline constexpr std::string_view kTurnEndTag = "<turn-end>";

// Core does not know whether the preset has a tool for failing a task (a
// node gets the node plugin's report_failure; another `tool_choice: final`
// preset may have none), so the failure exit is named conditionally. No
// "submit a partial result" fallback: a strict result schema rejects one, and
// the model would be pushed to fill the gaps with invented values.
inline llm::Message MakeTurnEndReminderMessage() {
    std::string body =
        std::string(kTurnEndTag) +
        "\nThis turn ends only through a tool call, and your reply made none. Make the call "
        "that ends it now: deliver your result through the tool that submits it. If the "
        "task cannot be done, report that through the tool for it, if you have one. Your "
        "reply above is not the result.\n</turn-end>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

// A real human prompt (a steering submission, a rewind target, a turn ending
// with something still awaiting a reply) vs. a User-role message that only
// carries the model's own tool answers arriving late (a non-blocking
// subagent's completion, a background task's result). Role alone cannot
// distinguish the two -- both are role User -- so every caller that cares
// about "did a human actually say something here" shares this one check
// rather than reimplementing the role+non-empty-TextBlock scan.

}  // namespace minimal::llm

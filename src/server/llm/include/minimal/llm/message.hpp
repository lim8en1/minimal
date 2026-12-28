#pragma once

#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::llm {

enum class Role { User, Assistant };

struct TextBlock {
    std::string text;
};

struct ThinkingBlock {
    std::string text;
    // The wire model name of the request that produced the block, stamped by
    // the provider that built it. Reasoning is replayed only to the model
    // that wrote it: after a mid-session model switch the old model's
    // thinking is not the new one's. Empty for blocks stored before it
    // existed, and cleared when the text is edited after the fact (a stream
    // guard's trim), so neither is replayed where the producer decides.
    std::string producer = {};
    // What the producing provider's platform sent beside the text and wants
    // back with it -- a signature over the text, a redacted or encrypted
    // blob, a platform's own reasoning record -- in a shape the provider
    // chooses. Opaque to everyone else: read only by the provider (and
    // dialect) that wrote it, and dropped with the producer when the text is
    // edited, since what it vouches for is the text as written. A block with
    // provider_data and no text is reasoning whose text the platform
    // withheld.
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

// A real human prompt (a steering submission, a rewind target, a turn ending
// with something still awaiting a reply) vs. a User-role message that only
// carries the model's own tool answers arriving late (a non-blocking
// subagent's completion, a background task's result). Role alone cannot
// distinguish the two -- both are role User -- so every caller that cares
// about "did a human actually say something here" shares this one check
// rather than reimplementing the role+non-empty-TextBlock scan.

}  // namespace minimal::llm

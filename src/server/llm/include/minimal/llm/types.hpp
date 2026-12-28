#pragma once

// The small llm types the tool and observer seams name: a tool's definition,
// why a response stopped, what it cost. Apart from chat.hpp so a header that
// carries one of them does not pull in the whole request/response model.

#include <string>

#include <nlohmann/json.hpp>

namespace minimal::llm {

struct ToolDefinition {
    std::string name;
    std::string description;
    nlohmann::json input_schema;
    // Grammar-constrained arguments (Anthropic `strict`, OpenAI
    // `function.strict`). The schema must then be strict-compatible: every
    // property required, additionalProperties false at every level.
    bool strict = false;
};

// The form the reply's TEXT must take: JSON satisfying `schema` (a JSON Schema
// object), decoded under the backend's native structured outputs (Anthropic
// `output_config.format`, OpenAI `response_format` json_schema, llama.cpp's
// schema grammar). Tool calls are not constrained by it, only the text.
struct ResponseSchema {
    // A short identifier, [A-Za-z0-9_-]{1,64}: OpenAI's json_schema.name.
    std::string name;
    nlohmann::json schema;
    // Exact enforcement where the backend has a mode for it (OpenAI
    // `strict`); the schema must then be strict-compatible (every property
    // required, additionalProperties false at every level). A backend that
    // always enforces (Anthropic, llama.cpp) ignores it.
    bool strict = false;
};

// Whether a backend can honour ChatRequest::response_schema
// (LlmProvider::response_schema_support).
enum class ResponseSchemaSupport {
    kNone,          // never: a preset that needs one refuses to run on it
    kWithoutTools,  // only on a request that offers no callable tool
                    // (tool_choice None, or no tools): llama.cpp refuses the pair
    kWithTools,     // on any request, beside callable tools
};

enum class StopReason {
    EndTurn,
    ToolUse,
    MaxTokens,
    StopSequence,
    ContentFilter,
    Refusal,
    // Cancellation is expected, not exceptional, so it does NOT surface as an
    // LlmError: the provider catches its own aborted transfer and returns a
    // partial ChatResponse carrying this stop reason.
    Cancelled,
    // The session was paused (SetPausedEvent): the turn ended at the
    // tool-call-return boundary -- the in-flight round ran to completion and
    // its results are persisted -- and no further provider call was made.
    // Distinct from Cancelled: "suspended, will continue", not "halted".
    Paused,
    // The turn's prompt was vetoed before anything ran or was persisted -- a
    // core.user_prompt_submit hook or a plugin turn gate (turn_gate.hpp). Never
    // produced by a provider.
    Rejected,
    // A plugin stopped the turn: a stream guard cut the response off
    // mid-stream (agent/stream_guard.hpp; a model stuck repeating itself), a
    // round guard stopped it between tool rounds (agent/round_guard.hpp; the
    // same calls getting the same results), or a round gate refused the next
    // request (agent/round_gate.hpp; a budget reached). Never produced by a
    // provider.
    Guarded,
    Unknown,
};

struct Usage {
    int input_tokens = 0, output_tokens = 0;
    int cache_read_input_tokens = 0, cache_creation_input_tokens = 0;
};

}  // namespace minimal::llm

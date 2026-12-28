#pragma once

// Tool-call arguments as a provider receives them, into the ToolUseBlock the
// loop runs. Out of message.hpp so a change here recompiles the providers
// that parse arguments, not every TU that holds a message.

#include <string_view>

#include "minimal/llm/message.hpp"

namespace minimal::llm {

// Marks a call whose arguments nest past kMaxJsonDepth, refused unparsed:
// an empty input, input_too_deep, and malformed_input naming the limit.
// ParseToolArguments calls it for arguments that arrive as text; a provider
// whose wire carries them as a JSON value inside the body (Anthropic's
// non-streaming response) calls it for the call its body scan found too deep.
void MarkToolInputTooDeep(ToolUseBlock& block);

// A tool call's raw arguments into `block.input`: empty text is an empty
// object; text that is not valid JSON, or nests past kMaxJsonDepth, is an
// empty object plus malformed_input. Shared by every provider (with
// MarkToolInputTooDeep where the arguments arrive as a JSON value) so the
// marker reads the same whichever backend produced the call -- and so the
// depth guard keeps the call too: thrown as a ParseError, one over-nested
// call failed the whole turn, its text and its other calls with it.
void ParseToolArguments(ToolUseBlock& block, std::string_view arguments);

}  // namespace minimal::llm

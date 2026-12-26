#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "minimal/llm/chat.hpp"
#include "minimal/llm/provider.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// Thrown on a malformed/unexpected JSON shape from either the non-streaming
// parser or the stream reassembler: OpenAiProvider's glue catches this and
// rethrows as LlmError(ParseError, ...). A failure the BACKEND reported in
// band is not a parse error -- both parsers throw that already classified.
struct OpenAiParseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

llm::StopReason MapFinishReason(const std::string& finish_reason);
// OpenAI's usage object (prompt_tokens, completion_tokens and
// prompt_tokens_details.cached_tokens), plus whatever the dialect reads
// (Dialect::ReadUsageExtras); cached tokens come out of input_tokens.
llm::Usage ParseUsage(const nlohmann::json& usage_json, const Dialect& dialect = GenericDialect());

// A response message's or stream delta's reasoning: the dialect's reading,
// else the `reasoning_content` string, else the `reasoning` string (anything
// else is none), and no data.
ext::provider_openai::ReasoningPiece ReadReasoning(const nlohmann::json& message_or_delta,
                                                  const Dialect& dialect);

// An id for a call the wire sent without one (the legacy `function_call`
// shape): "call_<response id>_<ordinal>", random in place of an absent
// response id. Shared by both parsers so a replayed history reads the same.
std::string SynthesizedCallId(const std::string& response_id, std::size_t ordinal);

// finish_reason "error" (a gateway's in-band failure marker) on a choice,
// and the error it becomes when no `error` object names the cause.
bool IsErrorFinishReason(const nlohmann::json& choice);
llm::LlmError FinishReasonError();

// Full non-streaming (stream:false) /chat/completions response body. Throws
// OpenAiParseError on a malformed shape, and a classified llm::LlmError when
// the body is an in-band failure (an `error` member, finish_reason "error").
// `producer` (the request's wire model) is stamped on the reasoning it reads
// (llm::ThinkingBlock::producer).
llm::ChatResponse ParseNonStreamingResponse(const nlohmann::json& body,
                                            const Dialect& dialect = GenericDialect(),
                                            const std::string& producer = "");

}  // namespace minimal::provider_openai

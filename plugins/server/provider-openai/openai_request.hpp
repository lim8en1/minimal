#pragma once

#include <nlohmann/json.hpp>

#include "minimal/llm/chat.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// ChatRequest -> OpenAI /chat/completions request body. Pure, no I/O.
//
// Returns the serialized body directly. The previous implementation built a
// nlohmann DOM of the whole history and dumped it -- two copies of every
// message per provider call -- which is the wrong shape for the 512k-1M token
// goal. Message text is now escaped straight into the output string; only
// small O(1)-sized pieces (tool definitions, tool_choice, `parameters` values)
// go through nlohmann.
//
// Merge order: request.parameters members are spliced in first, minus any key
// that names a structural field; every structural field below is then always
// written from `request`'s own members -- ARCHITECTURE.md's guarantee that a
// misconfigured `parameters` can tweak generation but never corrupt
// conversation/tool-calling mechanics. Dropping colliding parameter keys (not
// emitting them after the structural ones) preserves that guarantee without
// relying on how any given parser resolves duplicate JSON keys.
// `max_tokens` is structural for the same reason even though it is a typed
// ChatRequest member rather than a `parameters` knob.
// `stream` is a parameter, not a read off the request: the provider used to
// deep-copy the whole ChatRequest (tools vector with every schema DOM, the
// parameters object, the system string) per call AND PER RETRY ATTEMPT just
// to flip that one bool. The body is byte-identical across the attempts of
// one tool round; the flag is all that ever differed.
//
// THE DIALECT (minimal/ext/provider-openai/dialect.hpp) adds what a platform
// reads beyond the plain protocol: `parameters` keys it consumes instead of
// sending (ConsumesParameter), top-level fields written after the cap
// (ExtraBodyFields; a `parameters` key of the same name is dropped), and
// prompt-cache breakpoints (CacheMarking). With markers on, `system` becomes a
// content-part array carrying a `cache_control` breakpoint (tools render
// before system on the wire, so this one marker caches tools + system
// together), and the LAST wire message's content becomes a marked part array
// too -- the growing conversation tail, auto-advanced by the walk the same way
// provider-anthropic places its top-level breakpoint. The generic dialect
// marks nothing, consumes nothing and adds nothing: the body is the plain
// protocol. The tail message's `tool_calls` and assistant null-content cases
// carry no breakpoint (there is no text part to hang it on); the system
// breakpoint still covers the prefix there.
// max_tokens_field: the JSON key the output cap is emitted under -- the
// provider entry's options.max_tokens_field ("max_tokens" when empty, the
// historical spelling llama.cpp/vLLM accept; "max_completion_tokens" for
// newer OpenAI models). The active cap field is also DROPPED from
// `parameters` alongside the fixed structural keys, so the backend never
// sees two competing caps.
// REASONING REPLAY (replay_reasoning, default on; the entry's
// options.reasoning_replay): an assistant message carries back the thinking
// blocks THIS model wrote (ThinkingBlock::producer == request.model) --
// their text joined under the dialect's field (`reasoning_content` unless it
// says otherwise), plus what the dialect builds from their provider_data.
// Another model's reasoning, or a block with no producer, is never sent. A
// message with nothing but thinking is still skipped: there is nothing to
// hang it on.
std::string BuildRequestBody(const llm::ChatRequest& request, bool stream,
                             const std::string& max_tokens_field = "max_tokens",
                             const Dialect& dialect = GenericDialect(),
                             bool replay_reasoning = true);

// Tool definitions and tool_choice are small and structured; nlohmann is the
// right tool for them, and they are exposed individually so each translation
// rule gets its own focused test.
nlohmann::json ToOpenAiTools(const std::vector<llm::ToolDefinition>& tools);
nlohmann::json ToOpenAiToolChoice(const llm::ToolChoiceSpec& choice);

}  // namespace minimal::provider_openai

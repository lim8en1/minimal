#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/chat.hpp"

namespace minimal::provider_anthropic {

// ChatRequest -> Anthropic Messages API request body. Pure, no I/O.
//
// Serialized incrementally into a plain string, same rationale as
// provider-openai's BuildRequestBody: the history dominates the body and
// this project's stated goal is 512k-1M token histories, so a DOM of the
// whole thing (and a second one on dump()) is the wrong shape. Only
// O(1)-sized pieces (tool schemas, `parameters` values) go through nlohmann.
//
// CONSECUTIVE SAME-ROLE MESSAGES ARE MERGED. Anthropic's Messages API
// enforces strict user/assistant alternation and refuses two consecutive
// messages of the same role -- unlike OpenAI, which has no such rule.
// mention_expansion.hpp already documents this constraint (multi-block
// content in ONE message, specifically to avoid it); this builder is the
// second place it matters, since a compaction summary or an injected
// message can otherwise land next to another message of the same role.
// Content blocks from adjacent same-role llm::Messages are folded into one
// Anthropic message's content array rather than emitted as separate wire
// messages.
//
// SYSTEM AND CACHING: `system` is always emitted as a one-element block
// array (not a bare string) with an explicit `cache_control` breakpoint on
// it when ChatRequest::system is set -- tools render before system on the
// wire, so this one marker caches tools + system together (the
// session-constant, expensive part of the prefix). A top-level
// `cache_control` is also always attached to the request body, which
// Anthropic auto-places on the last cacheable block of the growing message
// tail -- the documented "robust combination for agent loops" (two of the
// four allowed breakpoints). `cache_ttl` ("5m", the default, or "1h") is
// read from `parameters.cache_ttl` and consumed there: it is not a real
// Anthropic request field, so it never reaches the output verbatim.
//
// `max_tokens` is REQUIRED by the Anthropic API, unlike ChatRequest's
// optional member. providers.json already lets an operator default it per
// -provider or per-model (see providers_config.hpp's "Provider-level
// values are defaults for every model"), so this throws
// std::invalid_argument only when NEITHER is configured -- the same
// validate-in-the-builder shape as provider-openai's ToOpenAiToolChoice.
//
// THINKING BLOCKS ARE REPLAYED WHEN REPLAYABLE. A block the provider signed
// (signature captured from the stream's signature_delta) or a redacted block
// (opaque data blob) -- both kept in the block's provider_data, see
// anthropic_thinking.hpp -- goes back to the API exactly as it was stored.
// Extended-thinking tool loops REQUIRE it: Anthropic rejects a tool loop
// whose assistant turn in progress lost its thinking. An UNSIGNED,
// non-redacted thinking block is still dropped: the API rejects or silently
// mishandles a resynthesized signature, so there is nothing valid to send.
// Nor is any block whose ThinkingBlock::producer is not request.model:
// another model's (a session that switched Claude models), whose signature
// is not the new model's to verify, and a block with no producer (stored
// before blocks were stamped, or edited by a stream guard), which cannot
// show it is this model's -- the same rule provider-openai applies. The API
// accepts the loss: only the turn in progress needs its thinking back, and
// its blocks carry the stamp every block has had since stamping began;
// earlier turns' thinking may be left out. So a pre-stamp session resumes
// with its earlier turns' reasoning unsent, not refused -- the one request
// the API does refuse is a continuation of a tool loop that was itself in
// progress before stamping (its thinking cannot be sent); the next turn
// starts clean. Blocks render in stored order,
// which puts thinking before the text/tool_use of its own message as the API
// requires. (A pathological adjacent-assistant merge that would place
// thinking AFTER text in one merged wire message cannot arise in this
// harness: assistant messages alternate with user tool-result messages, and
// thinking is always the first block of the model response that produced
// it.)
//
// FOR A COUNT (BodyFor::kCountTokens): the same content for
// /v1/messages/count_tokens, without what only a response needs --
// max_tokens (not required then), stream, the top-level cache breakpoint,
// and every parameter but `thinking`, which is sent as given.
//
// THINKING WINS OVER SAMPLING. With thinking on (the body carries a
// `thinking` that is not "disabled" -- an @effort variant's), the API takes
// temperature only at 1, top_p only from 0.95 to 1, and no top_k; a preset's
// other values would fail every request, so they are left out of it.
enum class BodyFor { kChat, kCountTokens };
std::string BuildRequestBody(const llm::ChatRequest& request, bool stream,
                             BodyFor purpose = BodyFor::kChat);

// The `parameters` keys BuildRequestBody leaves out of a chat body because
// thinking is on (above), in key order; empty when none are.
std::vector<std::string> SamplingDroppedForThinking(const llm::ChatRequest& request);

// SESSION ROUTING (default-on): the effective `x-session-id` header value for
// the request ("" = omit). OpenRouter accepts the header on every endpoint
// and uses it as its provider-sticky-routing key (whole session pinned to the
// endpoint whose prompt cache is warm, requests grouped in its logs); the
// real Anthropic API ignores custom headers and rejects unknown top-level
// body fields, which is why the HEADER is this backend's channel rather than
// provider-openai's body form. The value rides llm::ChatRequest::session_id
// (set by the agent loop from the harness session id, compaction summarizer
// included). A boolean `parameters` "session_id" is CONSUMED by
// BuildRequestBody (true keeps the dynamic value, false opts out); a STRING
// value passes through the body verbatim as a static routing key and
// suppresses the header, so OpenRouter's body-over-header precedence lands
// exactly one value on the wire.
std::string SessionIdHeaderValue(const llm::ChatRequest& request);

// Tool definitions and tool_choice are small and structured; nlohmann is the
// right tool for them, exposed individually so each translation rule gets
// its own focused test -- same split as provider-openai's equivalents.
nlohmann::json ToAnthropicTools(const std::vector<llm::ToolDefinition>& tools);
nlohmann::json ToAnthropicToolChoice(const llm::ToolChoiceSpec& choice);

}  // namespace minimal::provider_anthropic

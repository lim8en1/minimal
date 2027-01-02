#pragma once

#include <memory>
#include <optional>
#include <span>

#include <nlohmann/json.hpp>

#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_compactor.hpp"

#include "structured_prompt.hpp"

namespace minimal::compaction_structured {

using agent::CompactionRequest;
using agent::CompactionResult;
using agent::CompactionStrategy;

// The summary call's input as the template reads it: every blank string
// made "", and from every array the items with nothing in them (a blank
// string, an empty object or array) dropped -- a blank item is no entry, and
// kept it would render as an empty bullet.
nlohmann::json NormalizeSummary(const nlohmann::json& input);

// True when `summary` carries nothing: at any depth, every string in it
// blank, every array and object empty of anything else, and no number or
// boolean (a value a custom schema may summarize with); null carries
// nothing. Such a call is refused.
bool IsEmptySummary(const nlohmann::json& summary);

// The "structured" compaction strategy's Compactor half: the same call
// compact_messages makes -- verbatim range, preset sampling, session routing
// key, cancel sink, and the refusals for blank prompt / LlmError / Cancelled /
// MaxTokens / ContentFilter / Refusal -- with the summarizer's output
// requested as a record_summary tool call (offered, NOT forced: a forced
// tool_choice invalidates the messages cache and is a 400 on newer Claude
// models) whose input is `prompt`'s schema, rendered through its template.
//
// Degradation policy (why this does not just refuse): a refusal re-fires next
// turn while occupancy keeps climbing toward a hard 400, and no portable
// enforcement story exists for a schema across OpenAI strict mode,
// Anthropic, and llama.cpp. So a call that does not match the schema, or
// whose input the template cannot render, becomes a framed free-text summary
// of its input (as JSON, normalized by NormalizeSummary), logged: a compaction never fails because of
// the schema or the template. REFUSAL (nullopt) is reserved for: no tool
// call with no usable text (the free-text fallback's own refusal), text
// beside a call to another tool (the model carrying on, not summarizing), a
// record_summary call that carries nothing (IsEmptySummary), a reply a
// content filter or a refusal stopped, and tool-call args that are not a
// JSON object. A provider that ignored the tool but produced text degrades to
// a framed free-text summary, logged -- the same head shape compact_messages
// returns.
//
// `prompt.instruction` is sent as the instruction. A custom prompt on the
// request is sent in its place, and so is the request's free-text prompt
// when the instruction is blank: text is the expected reply, and a
// record_summary call is taken. A blank prompt to send goes to core's
// free-text summarizer, which refuses it.
std::optional<CompactionResult> compact_messages_structured(
    std::span<const llm::Message> messages_to_compact, llm::LlmProvider& provider,
    const CompactionRequest& request, const StructuredPrompt& prompt);

// The "structured" strategy: core's cut selection (where to cut is orthogonal
// to how to summarize), this summarizer, and record_summary as its request
// tool, always -- a session compacting with it declares the tool whatever
// the instruction holds; a preset's own definition (the plugin's definition
// builder) replaces the built-in one. Each compaction uses the prompt the
// session's preset bound (CompactionRequest::preset_state); a request that
// carries none (a preset resolved without this plugin's binder: direct
// callers, tests) uses `store`'s default prompt as it is now.
CompactionStrategy MakeStructuredCompactionStrategy(std::shared_ptr<PromptStore> store);

}  // namespace minimal::compaction_structured

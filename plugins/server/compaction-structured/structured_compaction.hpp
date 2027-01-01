#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/common/live_value.hpp"

namespace minimal::compaction_structured {

using agent::CompactionRequest;
using agent::CompactionResult;
using agent::CompactionStrategy;

// The structured summary tool. The agent loop puts its definition on EVERY
// main request (so the summarizer request, which reuses that request's tools,
// keeps the prompt cache) and answers a stray call outside compaction with a
// no-op error result instead of executing anything.
inline constexpr std::string_view kRecordSummaryToolName = "record_summary";

// strict: true, schema strict-compatible (all properties required,
// additionalProperties false throughout).
llm::ToolDefinition MakeRecordSummaryToolDefinition();

// One entry of the structured summary's `important` section. `name` must be a
// verbatim identifier -- a file path, tool name, MCP call, or a `topics` entry
// -- the key the continuing model can resolve without guessing; that contract
// is the summarizer's instructions' to state (the wire schema carries no
// field descriptions), not this struct's, which only carries what survived
// parsing.
struct ImportantItem {
    std::string name;
    std::string why;
    std::string how;  // optional at parse; omitted at render when empty
};

// The structured summary's fields, in the order RenderStructuredSummary emits
// them -- urgency for the continuing model first. This declared order IS the
// render order and the wire schema's property order; keep the three in sync.
// The only hard requirement is current_task (keystone: a summary whose task is
// wrong is unreadable however good the rest is); every list degrades to
// "section absent" when empty, per the validation policy in the .cpp.
struct StructuredSummary {
    std::string current_task;
    // Kept apart from lessons: what the user told the agent to do is an
    // instruction that must survive, not a finding it may weigh.
    std::vector<std::string> user_instructions;
    std::vector<std::string> done;
    std::vector<std::string> next_steps;
    std::vector<std::string> topics;
    std::vector<ImportantItem> important;
    std::vector<std::string> lessons;
    std::vector<std::string> future_tasks;
};

// kSummaryFraming + one "## Section" per non-empty field in declared order.
// `current_task` renders as a paragraph under its header; list items render as
// "- " bullets; `important` items render as "- <name> -- <why> (how: <how>)",
// the "(how: ...)" suffix omitted when `how` is empty. The output is plain
// text -- byte-shape identical in kind to the free-text head, so checkpoint,
// resume, and the wire see nothing new.
std::string RenderStructuredSummary(const StructuredSummary& summary);

// The "structured" compaction strategy's Compactor half: the same call
// compact_messages makes -- verbatim range, preset sampling, session routing
// key, cancel sink, and the refusals for blank prompt / LlmError / Cancelled /
// MaxTokens / ContentFilter / Refusal -- with the summarizer's output requested as a `record_summary`
// tool call (offered, NOT forced: a forced tool_choice invalidates the
// messages cache and is a 400 on newer Claude models) whose input is the
// schema below, parsed and
// rendered through StructuredSummary.
//
// Degradation policy (why this does not just refuse): a refusal re-fires next
// turn while occupancy keeps climbing toward a hard 400, and no portable
// enforcement story exists for the schema's required/minItems across OpenAI
// strict mode, Anthropic, and llama.cpp. So missing current_task renders with
// a visible "(current task: not reported)" marker and a warn rather than
// failing six good fields; non-string array items and `important` entries
// without a name are filtered with a warn; duplicate topics/important names
// are kept with a warn (the list shape makes them detectable, which a dynamic
// key object would not be). REFUSAL (nullopt) is reserved for: no tool call
// with no usable text (the free-text fallback's own refusal), text beside a
// call to another tool (the model carrying on, not summarizing), a
// record_summary call with no usable field, a reply a content filter or a
// refusal stopped, and tool-call args that do not parse as JSON at all. A provider that ignored tool_choice
// but produced text degrades to a framed free-text summary, logged -- the
// same head shape compact_messages returns.
// `instruction` is prompts/compression-structured.md's body; blank degrades
// to core's free-text summarizer. A custom prompt on the request is sent in
// its place: text is its expected reply, and a record_summary call is taken.
std::optional<CompactionResult> compact_messages_structured(
    std::span<const llm::Message> messages_to_compact, llm::LlmProvider& provider,
    const CompactionRequest& request, const std::string& instruction);

// The "structured" strategy: core's cut selection (where to cut is orthogonal
// to how to summarize), this summarizer, and record_summary as its request
// tool. Registered by this plugin (plugin.cpp), beside core's "summarize".
// The instruction is read at each compaction from `instruction`, which
// ReloadStructuredInstruction replaces; whether the strategy is structured at
// all -- record_summary rides every session's requests -- is decided here.
CompactionStrategy MakeStructuredCompactionStrategy(
    std::shared_ptr<const common::LiveValue<std::string>> instruction);

// The reloadable cache's refresh (agent::ReloadRegistry): re-reads `path`
// into `instruction` when its text changed. Only an edit of a structured
// instruction is taken: one that appears where there was none, or goes
// blank or unparseable, would add or drop the record_summary tool every
// session's requests carry -- that waits for a restart, reported as a
// problem, and the instruction in use stays.
agent::ReloadReport ReloadStructuredInstruction(common::LiveValue<std::string>& instruction,
                                                const std::filesystem::path& path);

// prompts/compression-structured.md's body, read once at load. Missing,
// blank or unparseable (an unterminated frontmatter block, invalid YAML)
// returns "" with a warning naming the file, and the strategy runs as core's
// free-text summarizer: a user-edited file must not fail the registration --
// for a bundled plugin that aborts the server's startup.
std::string LoadStructuredInstruction(const std::filesystem::path& path);

}  // namespace minimal::compaction_structured

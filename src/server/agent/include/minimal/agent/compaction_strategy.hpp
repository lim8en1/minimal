#pragma once

// S4: opens compaction strategy to plugins. Of every core-only subsystem,
// this is the one most worth it -- users genuinely differ (summarize /
// drop-oldest / tool-result-elide / external KV), and the deferred
// `llamacpp-kv` plugin needs exactly this seam.
//
// A "strategy" bundles the two independent halves already declared in
// context_compactor.hpp:
//   - CutSelector: proposes a candidate cut index over the working history.
//   - Compactor: summarizes the range core has ALREADY snapped to a safe
//     tool-call boundary (snap_compaction_boundary always runs, regardless
//     of which strategy proposed the candidate -- see agent_loop.cpp's
//     Compact()). A strategy cannot bypass that invariant even by mistake.
//
// Mirrors llm::ModelCatalogRegistry exactly: string-keyed, first
// registration wins, Register takes the value directly (no factory) because
// a strategy holds no per-instance state -- ProposeCut/Summarize take
// everything they need as parameters, the same statelessness contract
// LlmProvider and ModelCatalog already carry.

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/agent/context_compactor.hpp"
#include "minimal/plugins/attributed_registry.hpp"

namespace minimal::agent {

struct CompactionStrategy {
    CutSelector cut_selector;
    Compactor summarize;
    // Tools the summarizer request asks the model to call (a structured
    // strategy's record_summary). They ride every main request of a session
    // compacting with this strategy -- the summarizer reuses the main tools
    // array, so the prompt cache covers the history -- and a model call to one
    // outside a compaction is answered with `stray_call_reply`, never executed.
    // A preset-scoped definition of the same name (PresetToolDefinitionBuilder,
    // frozen on the preset at resolve) replaces one for that preset's
    // sessions; the summarizer reads the matching state through
    // CompactionRequest::preset_state.
    std::vector<llm::ToolDefinition> request_tools;
    std::string stray_call_reply;
};

class CompactionStrategyRegistry : public plugins::AttributedRegistry<CompactionStrategy> {
public:
    // False if either half of `strategy` is unset or `kind` is already taken
    // (recorded in collisions()).
    bool Register(std::string kind, CompactionStrategy strategy);

    // nullptr when no plugin (or core) registered a strategy for this kind.
    // settings.json's compaction.compaction_strategy naming an unregistered kind
    // is a startup sanity-check warning, not a crash -- the session falls
    // back to the built-in behavior (see loop_types.hpp's LoopConfig) -- and
    // refused when /config saves it (UnregisteredStrategyError).
    const CompactionStrategy* Find(std::string_view kind) const { return FindEntry(kind); }

    // Each registered strategy's stray-call reply by tool name: what the
    // loop answers a call to one with, whichever strategy its session uses.
    std::map<std::string, std::string> StrayCallReplies() const;
    // Each request tool's name with the plugin that registered its strategy
    // ("" for core), once per (plugin, name): what name resolution claims in
    // the tool namespace, so a registered tool cannot share one.
    std::vector<std::pair<std::string, std::string>> RequestToolOwners() const;
};

// Why `kind` cannot be selected: it names no registered strategy. Lists the
// ones that are, for the operator's /config answer.
std::string UnregisteredStrategyError(const CompactionStrategyRegistry& registry,
                                      std::string_view kind);

// The built-in "summarize" strategy: today's production behavior.
// ProposeCut is a keep_recent_tokens (W11) token-budget walk from the tail,
// so a giant recent tool result is kept whole or pushes the cut before it,
// never split; with no budget (0) it cuts at history.size()/2, and with no
// count for a message (no additive token counter) it keeps the trailing
// turn. Summarize is
// compact_messages, calling the provider with the preset's compression
// prompt. Registered by CORE in main.cpp, not a plugin, so the default path
// is never plugin-dependent.
CompactionStrategy MakeSummarizeCompactionStrategy();

// The cut-selection half of "summarize", exposed because the "structured"
// strategy shares it verbatim -- where to cut is orthogonal to how to
// summarize, and duplicating the walk would let the two drift.
std::size_t ProposeSummarizeCut(const std::vector<llm::Message>& history,
                                std::int64_t keep_recent_tokens, const MessageTokenCount& count);

}  // namespace minimal::agent

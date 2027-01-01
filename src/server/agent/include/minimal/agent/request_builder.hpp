#pragma once

// Builds what the provider is sent: the system prompt (preset body + project
// context), the tools array (allowed tools, live tool-source groups, the
// summary tool, preset overrides, spawn/skill strips), the full ChatRequest,
// and the context figures the compaction trigger uses (counted by the
// ContextMeter over exactly what the request carries). Read-only over
// the loop's state -- it writes nothing but its own tool-group list -- so it can
// be reasoned about (and benchmarked) in isolation.
//
// Holds REFERENCES to the loop's preset, config, working history and token
// accumulator: they are members of the owning AgentLoop, which outlives the
// builder and mutates them in place (SetPreset assigns, the history is
// rewritten through WorkingHistory), so the references always see the current
// value. Worker-thread only, like the loop.
//
// The system prompt + tools array is CACHED: it is identical across the rounds
// of a session until the preset, the tool groups or the registry change, and
// rebuilding it (every definition's JSON schema deep-copied, merged and sorted)
// ran two or three times per provider round. The owner invalidates on
// SetPreset/SetToolGroups; registry changes -- which can come from other
// threads (an MCP server reconnecting) -- are caught by its generation().

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/context_meter.hpp"
#include "minimal/agent/loop_types.hpp"
#include "minimal/agent/working_history.hpp"
#include "minimal/llm/chat.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/token_accounting.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace minimal::agent {

// The registered tools a session of `preset` is offered, in registry order:
// preset.tools (permission keys), minus the session's `withheld`
// tools (declared names: LoopConfig::withheld_tools), with its
// preset-scoped definitions swapped in and the ones they withhold (an empty
// name) dropped, and the {tool:<name>} references in every description
// rendered as surface names (tool_references.hpp). Not tool-source groups or
// compaction strategy tools, which RequestBuilder adds with their own text (an
// MCP server's descriptions are its own), withheld names still dropped. The
// one definition of "what this preset offers": the
// request's tools array and what context contributors are told
// (ContextRequest::tool_keys) are both built from it.
std::vector<llm::ToolDefinition> OfferedToolDefinitions(
    const AgentPreset& preset, const tools::ToolRegistry& registry,
    const std::vector<std::string>& withheld = {});

class RequestBuilder {
public:
    RequestBuilder(const AgentPreset& preset, std::string project_context,
                   tools::ToolRegistry& registry, const LoopConfig& config,
                   const WorkingHistory& working, const llm::TokenAccumulator& tokens,
                   const ContextMeter& meter, std::function<bool()> is_cancelled,
                   const std::string& session_id,
                   const CompactionStrategyRegistry* compaction_strategies = nullptr)
        : preset_(preset),
          project_context_(std::move(project_context)),
          registry_(registry),
          config_(config),
          working_(working),
          tokens_(tokens),
          meter_(meter),
          is_cancelled_(std::move(is_cancelled)),
          session_id_(session_id),
          compaction_strategies_(compaction_strategies) {}

    // Live tool-source groups (e.g. MCP servers) whose tools ride every request.
    // The session's active tool groups; read on the worker, which is also
    // the only writer (Session::RefreshToolSources).
    const std::vector<std::string>& tool_groups() const { return tool_groups_; }
    void SetToolGroups(std::vector<std::string> groups) {
        tool_groups_ = std::move(groups);
        InvalidateSystemAndTools();
    }

    // The preset, or the config's compaction strategy, changed under the
    // builder's reference (AgentLoop::SetPreset, SetCompactionStrategy).
    void InvalidateSystemAndTools() { cache_.reset(); }

    // The session's own parts of the system prompt, around the preset body:
    // its starter's prefix before it (a child's prompts/<name>.md; "" none)
    // and its context tail after it. Session properties, so a preset switch
    // keeps both; replaced only when the session re-renders them (a switch
    // re-renders the tail, /reload both).
    void SetSystemPrefix(std::string prefix) {
        system_prefix_ = std::move(prefix);
        InvalidateSystemAndTools();
    }
    void SetProjectContext(std::string project_context) {
        project_context_ = std::move(project_context);
        InvalidateSystemAndTools();
    }
    const std::string& project_context() const { return project_context_; }

    // The system prompt and tools array alone -- what the compactor reuses so its
    // request shares the prompt-cache prefix. messages stays out: copying the
    // history just to read these two fields was a RAM spike on a 512k-1M-token
    // session at every compaction check, resume and rewind.
    struct SystemAndTools {
        std::optional<std::string> system;
        std::vector<llm::ToolDefinition> tools;
    };
    // A COPY of the cached value (the request owns its tools array). Callers
    // that only need to read it use CachedSystemAndTools().
    SystemAndTools BuildSystemAndTools() const;
    const SystemAndTools& CachedSystemAndTools() const;

    // The full request. messages BORROWS the history (a span), so the request
    // must not outlive it.
    llm::ChatRequest BuildChatRequest() const;

    // The context the next request carries (system + project context +
    // tools + history), sized over the same cached construction
    // BuildChatRequest uses, so the two cannot drift: anchored to the last
    // report, or counted whole (ContextMeter::Measure). nullopt: no counter
    // can count it. `limit`: the figure a decision compares it to, the
    // window when none is given.
    std::optional<std::int64_t> ContextTokens(
        std::optional<std::int64_t> limit = std::nullopt) const;
    // What the next request is sized as, and the output cap it will carry --
    // the figures BuildChatRequest uses, for a caller that must judge the
    // request before building it (a round gate). The anchored figure alone
    // (ContextMeter::Measured::calibrated); otherwise the count or the last
    // reported occupancy, whichever is larger; the report alone with no
    // count; nullopt with neither.
    std::optional<std::int64_t> NextRequestInputTokens(
        std::optional<std::int64_t> limit = std::nullopt) const;
    std::optional<int> NextRequestOutputCap() const;
    // The fixed part alone (system + project context + tools): what no
    // compaction can remove. nullopt: no additive counter.
    std::optional<std::int64_t> FixedContextTokens() const;
    // The working history alone. nullopt: no additive counter.
    std::optional<std::int64_t> HistoryTokens() const { return meter_.HistoryTokens(); }
    // The cached system prompt and tools as the meter counts them.
    FixedPart Fixed() const;

private:
    std::optional<std::int64_t> LimitOr(std::optional<std::int64_t> limit) const;

public:

    // The byte ceiling for one tool result: the configured cap, tightened to
    // tools.max_result_window_percent of the model's window (at
    // kConservativeBytesPerToken), so one result can never fill the context on
    // its own. 0 = no ceiling.
    std::int64_t ToolResultByteCap() const;

    // The bytes a tool round's results may add, all together, and still leave
    // the compaction headroom free: the window minus the next request's size
    // (NextRequestInputTokens) minus kCompactionHeadroom*, converted at
    // kConservativeBytesPerToken -- the new results are unmeasured, and dense
    // output runs ~2 bytes a token. nullopt: no known window or no known
    // size, nothing to fit against.
    std::optional<std::int64_t> ToolRoundRoomBytes() const;

    // The room a compaction keeps free on a window (kCompactionHeadroom*).
    static std::int64_t CompactionHeadroomTokens(std::int64_t window);

private:
    SystemAndTools ComputeSystemAndTools() const;

    struct Cache {
        SystemAndTools value;
        std::uint64_t registry_generation = 0;
        // Names this content for the meter's cached count of it: a rebuild
        // takes a new one.
        std::uint64_t version = 0;
    };
    // Rebuilt on first use after an invalidation or a registry change.
    const Cache& EnsureCache() const;

    const AgentPreset& preset_;
    std::string system_prefix_;
    std::string project_context_;  // rendered at session creation and at each preset switch
    tools::ToolRegistry& registry_;
    const LoopConfig& config_;
    const WorkingHistory& working_;
    const llm::TokenAccumulator& tokens_;
    const ContextMeter& meter_;
    std::function<bool()> is_cancelled_;
    const std::string& session_id_;
    // What the effective compaction strategy, whose request tools every
    // request declares, resolves against; null: none are declared.
    const CompactionStrategyRegistry* compaction_strategies_;
    std::vector<std::string> tool_groups_;
    mutable std::optional<Cache> cache_;
};

}  // namespace minimal::agent

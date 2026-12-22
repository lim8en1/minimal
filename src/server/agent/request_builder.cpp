#include "minimal/agent/request_builder.hpp"

#include <algorithm>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/units.hpp"
#include "tool_result_caps.hpp"

namespace minimal::agent {

std::vector<llm::ToolDefinition> OfferedToolDefinitions(const AgentPreset& preset,
                                                        const tools::ToolRegistry& registry) {
    std::vector<llm::ToolDefinition> out = registry.DefinitionsFor(preset.tools);
    // Hard rule, not preset config: a subagent never gets the spawn tool, so
    // a misconfigured preset cannot reopen recursion -- subagents are flat,
    // one level deep. And fail-closed: a preset whose allowed_subagents
    // resolved to an explicit EMPTY list gets none either, exactly like a
    // tool a definition builder withholds -- advertising a tool every call of
    // which would be refused is worse than offering none. Stripped from the
    // definitions, not from the allowed list, which "*" would re-admit it past.
    const bool may_spawn = !preset.is_subagent && !(preset.allowed_subagents.has_value() &&
                                                    preset.allowed_subagents->empty());
    if (!may_spawn) {
        std::erase_if(out, [](const llm::ToolDefinition& def) {
            return def.name == kSpawnSubagentToolName;
        });
    }
    // Preset-scoped definitions replace the static ones name-for-name. They
    // were built once at preset resolve and frozen on the preset, so this is
    // one map lookup per tool and the request prefix -- which the provider's
    // prompt cache keys on -- never shifts mid-session.
    //
    // Builders key their definition by the name the tool DECLARED; an aliased
    // tool is listed under its surface name. The lookup goes through the
    // original, and the replacement keeps the surface name: a miss here once
    // left an aliased submit_result advertising a property-less schema while
    // it validated against the preset's real one.
    for (auto& def : out) {
        const std::string original = registry.OriginalNameFor(def.name);
        if (const auto it = preset.tool_definition_overrides.find(original);
            it != preset.tool_definition_overrides.end()) {
            std::string surface = std::move(def.name);
            def = it->second;
            if (!def.name.empty()) def.name = std::move(surface);  // empty: withheld, below
        }
        // Descriptions are free text written against original names -- bash's
        // names wait_tasks, python_exec's names python_output -- and are not
        // rewritten: "read" or "message" is also an English word. The renamed
        // tool says once what it used to be called instead. Not when another
        // tool still answers to that name (an alias that resolved a
        // collision): there the sentence would point the model away from a
        // live tool.
        if (!def.name.empty() && original != def.name && registry.Find(original) == nullptr) {
            def.description += "\n\nTool descriptions may call this tool `" + original +
                               "`; call it as `" + def.name + "`.";
        }
    }
    // A builder that withholds its tool from this preset answers an
    // EMPTY-named definition (the skill tool with no skill allowed): the tool
    // would only ever return errors, so the preset does not offer it.
    std::erase_if(out, [](const llm::ToolDefinition& def) { return def.name.empty(); });
    return out;
}

const RequestBuilder::Cache& RequestBuilder::EnsureCache() const {
    // Read the generation BEFORE building: a registry change racing the build
    // leaves a stale generation behind, so the next call rebuilds instead of
    // trusting a value that may predate the change.
    const std::uint64_t generation = registry_.generation();
    if (!cache_ || cache_->registry_generation != generation) {
        Cache fresh;
        fresh.value = ComputeSystemAndTools();
        fresh.fixed_bytes = FixedBytes(fresh.value.system, fresh.value.tools);
        fresh.registry_generation = generation;
        cache_ = std::move(fresh);
    }
    return *cache_;
}

const RequestBuilder::SystemAndTools& RequestBuilder::CachedSystemAndTools() const {
    return EnsureCache().value;
}

RequestBuilder::SystemAndTools RequestBuilder::BuildSystemAndTools() const {
    return EnsureCache().value;
}

RequestBuilder::SystemAndTools RequestBuilder::ComputeSystemAndTools() const {
    SystemAndTools out;
    if (!preset_.system_prompt.empty()) out.system = preset_.system_prompt;
    // Project context appends AFTER the preset body: both are constant within
    // the session, so the request's prefix -- which the provider's prompt cache
    // keys on -- is stable either way, but appending keeps the preset's own
    // text at the very front across /agent switches.
    if (!project_context_.empty()) {
        if (out.system) *out.system += "\n\n";
        else out.system = std::string();
        *out.system += project_context_;
    }

    out.tools = OfferedToolDefinitions(preset_, registry_);
    // Live MCP tools for the allowed-and-alive servers, merged into the same
    // sorted order -- this request is rebuilt every turn, so the merge must
    // preserve the deterministic prefix the prompt cache keys on.
    std::vector<llm::ToolDefinition> group_defs = registry_.DefinitionsForGroups(tool_groups_);
    out.tools.insert(out.tools.end(), group_defs.begin(), group_defs.end());
    // Compaction strategies' tools ride every request, whatever the preset
    // allows: a summarizer request reuses this exact tools array (plus one
    // appended instruction), so the tool must already be in it for the
    // prompt cache to cover the history. A stray call outside compaction
    // is answered in RunToolRound, never executed.
    out.tools.insert(out.tools.end(), config_.strategy_tools.begin(),
                     config_.strategy_tools.end());
    std::sort(out.tools.begin(), out.tools.end(),
              [](const llm::ToolDefinition& a, const llm::ToolDefinition& b) {
                  return a.name < b.name;
              });
    return out;
}

llm::ChatRequest RequestBuilder::BuildChatRequest() const {
    llm::ChatRequest request;
    const Cache& cache = EnsureCache();
    const std::int64_t input_tokens = NextRequestInputTokens();
    request.system = cache.value.system;
    request.tools = cache.value.tools;
    request.messages = working_.messages();
    request.should_abort = is_cancelled_;
    request.model = preset_.provider.model_name;
    request.parameters = preset_.parameters;
    request.max_tokens = FitOutputCap(preset_.max_tokens, preset_.context_window_tokens, input_tokens);
    // The harness session id, riding every request this loop builds -- the
    // opt-out (parameters "session_id": false) is the provider builder's
    // decision, made per request from the parameters riding alongside.
    request.session_id = session_id_;
    request.stream = true;
    // Main-loop requests only: the summarizer builds its own request
    // (BuildSummarizerRequest) and must stay free to answer in text. Constant
    // for the session, so it never disturbs the prompt-cache prefix. With no
    // tools on offer there is nothing to require.
    // Final is the loop's to apply, to the one request after a prose ending.
    if (preset_.tool_choice == PresetToolChoice::Required && !request.tools.empty()) {
        request.tool_choice.kind = llm::ToolChoiceKind::Required;
    }
    return request;
}

// The estimate is built FROM the same cached system/tools BuildChatRequest
// uses -- system prompt, project context and tools array included -- rather
// than alongside it, so the two cannot drift: a /agent switch, a
// project-context load or an allowed-tools change invalidate the one cache
// both read. The history half is WorkingHistory's running count, so neither
// half walks anything per call. The bytes/4 roughness matches
// estimate_tokens, which is deliberate: the first real response replaces the
// estimate with the backend's ground truth anyway.
std::int64_t RequestBuilder::EstimateContextTokens() const {
    return EstimatedTokensFromBytes(EnsureCache().fixed_bytes) + working_.estimated_tokens();
}

// The larger of the fresh estimate and the last backend-reported occupancy:
// the estimate can undercount, the occupancy lags a round.
std::int64_t RequestBuilder::NextRequestInputTokens() const {
    return std::max(EstimateContextTokens(), tokens_.last_occupancy());
}

std::optional<int> RequestBuilder::NextRequestOutputCap() const {
    return FitOutputCap(preset_.max_tokens, preset_.context_window_tokens,
                        NextRequestInputTokens());
}

std::int64_t RequestBuilder::FixedContextTokens() const {
    return EstimatedTokensFromBytes(EnsureCache().fixed_bytes);
}

std::int64_t RequestBuilder::EstimateContextTokens(const std::optional<std::string>& system,
                                              const std::vector<llm::ToolDefinition>& tools) const {
    return EstimatedTokensFromBytes(FixedBytes(system, tools)) + working_.estimated_tokens();
}

std::int64_t RequestBuilder::FixedBytes(const std::optional<std::string>& system,
                                        const std::vector<llm::ToolDefinition>& tools) {
    std::int64_t bytes = system ? static_cast<std::int64_t>(system->size()) : 0;
    for (const auto& def : tools) {
        bytes += static_cast<std::int64_t>(def.name.size() + def.description.size());
        bytes += JsonSizeEstimate(def.input_schema);
    }
    return bytes;
}

std::int64_t RequestBuilder::CompactionHeadroomTokens(std::int64_t window) {
    return std::max(kCompactionHeadroomMinTokens,
                    common::PercentOf(window, kCompactionHeadroomPercent));
}

std::optional<std::int64_t> RequestBuilder::ToolRoundRoomBytes() const {
    if (!preset_.context_window_tokens || *preset_.context_window_tokens <= 0) return std::nullopt;
    const std::int64_t window = *preset_.context_window_tokens;
    const std::int64_t occupancy = std::max(EstimateContextTokens(), tokens_.last_occupancy());
    const std::int64_t room = window - occupancy - CompactionHeadroomTokens(window);
    return std::max<std::int64_t>(room, 0) * kConservativeBytesPerToken;
}

std::int64_t RequestBuilder::ToolResultByteCap() const {
    std::int64_t cap = config_.max_tool_result_bytes;
    // The window term is a share of the window converted to BYTES at the
    // conservative ratio -- the window itself is in tokens, and using it as a
    // byte count let one result take the whole window or more.
    if (config_.max_tool_result_window_percent > 0 && preset_.context_window_tokens &&
        *preset_.context_window_tokens > 0) {
        const std::int64_t window_cap = std::max<std::int64_t>(
            common::PercentOf(*preset_.context_window_tokens,
                              config_.max_tool_result_window_percent) *
                kConservativeBytesPerToken,
            kMinToolResultCapBytes);
        cap = cap > 0 ? std::min(cap, window_cap) : window_cap;
    }
    return cap;
}

}  // namespace minimal::agent

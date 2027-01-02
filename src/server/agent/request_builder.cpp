#include "minimal/agent/request_builder.hpp"

#include <algorithm>
#include <atomic>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/units.hpp"
#include "tool_result_caps.hpp"

namespace minimal::agent {

std::vector<llm::ToolDefinition> OfferedToolDefinitions(const AgentPreset& preset,
                                                        const tools::ToolRegistry& registry,
                                                        const std::vector<std::string>& withheld) {
    std::vector<llm::ToolDefinition> out = registry.DefinitionsFor(preset.tools);
    // The session's withheld tools, whatever the preset lists: a session
    // property (a child that may start no children of its own), so a preset
    // -- or a later /agent -- cannot buy them back. Stripped from the
    // definitions by declared name, so an alias is withheld with its tool.
    if (!withheld.empty()) {
        std::erase_if(out, [&](const llm::ToolDefinition& def) {
            return std::find(withheld.begin(), withheld.end(), registry.OriginalNameFor(def.name)) !=
                   withheld.end();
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
    }
    // A builder that withholds its tool from this preset answers an
    // EMPTY-named definition (the skill tool with no skill allowed): the tool
    // would only ever return errors, so the preset does not offer it.
    std::erase_if(out, [](const llm::ToolDefinition& def) { return def.name.empty(); });
    // Descriptions name other tools -- and themselves -- by {tool:<name>}
    // references to the name each DECLARED; rendered here, the one point
    // every offered definition passes, under the surface names the model
    // calls. After the override so a preset-scoped definition renders like a
    // static one, and from the surface name each definition now carries, so
    // an unqualified reference prefers the declaring tool's own plugin.
    registry.ResolveToolReferences(out);
    return out;
}

namespace {

// Unique across builders, not per builder: the meter keys its counts of the
// fixed part on it, and a meter can outlive the builder it first counted for.
std::uint64_t NextCacheVersion() {
    static std::atomic<std::uint64_t> versions{0};
    return ++versions;
}

}  // namespace

const RequestBuilder::Cache& RequestBuilder::EnsureCache() const {
    // Read the generation BEFORE building: a registry change racing the build
    // leaves a stale generation behind, so the next call rebuilds instead of
    // trusting a value that may predate the change.
    const std::uint64_t generation = registry_.generation();
    if (!cache_ || cache_->registry_generation != generation) {
        Cache fresh;
        fresh.value = ComputeSystemAndTools();
        fresh.registry_generation = generation;
        fresh.version = NextCacheVersion();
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
    // The starter's prefix leads (a child's "you are a subagent"), then the
    // preset's own text: the prefix is the session's, so a switch keeps it.
    if (!system_prefix_.empty()) {
        out.system = system_prefix_ + "\n" + preset_.system_prompt;
    } else if (!preset_.system_prompt.empty()) {
        out.system = preset_.system_prompt;
    }
    // Project context appends AFTER the preset body: both are constant within
    // the session, so the request's prefix -- which the provider's prompt cache
    // keys on -- is stable either way, but appending keeps the preset's own
    // text at the very front across /agent switches.
    if (!project_context_.empty()) {
        if (out.system) *out.system += "\n\n";
        else out.system = std::string();
        *out.system += project_context_;
    }

    out.tools = OfferedToolDefinitions(preset_, registry_, config_.withheld_tools);
    // Live MCP tools for the allowed-and-alive servers, merged into the same
    // sorted order -- this request is rebuilt every turn, so the merge must
    // preserve the deterministic prefix the prompt cache keys on.
    std::vector<llm::ToolDefinition> group_defs = registry_.DefinitionsForGroups(tool_groups_);
    // A withheld tool stays withheld when a live source group carries it too.
    if (!config_.withheld_tools.empty()) {
        std::erase_if(group_defs, [&](const llm::ToolDefinition& def) {
            return std::find(config_.withheld_tools.begin(), config_.withheld_tools.end(),
                             registry_.OriginalNameFor(def.name)) != config_.withheld_tools.end();
        });
    }
    out.tools.insert(out.tools.end(), group_defs.begin(), group_defs.end());
    // The session's compaction strategy's tools ride every request, whatever
    // the preset allows: a summarizer request reuses this exact tools array
    // (plus one appended instruction), so the tool must already be in it for
    // the prompt cache to cover the history. Only the strategy this session
    // compacts with: another's tool would cost every request its tokens for
    // nothing. A stray call outside compaction is answered in RunToolRound,
    // never executed. A preset-scoped definition of one (a definition
    // builder of the same name, frozen at resolve) replaces it, as it does a
    // registered tool's: a strategy whose schema follows the preset declares
    // the one its session summarizes with.
    const auto& strategy_tools = config_.EffectiveStrategy(preset_, compaction_strategies_).request_tools;
    for (const auto& tool : strategy_tools) {
        const auto it = preset_.tool_definition_overrides.find(tool.name);
        const bool scoped =
            it != preset_.tool_definition_overrides.end() && !it->second.name.empty();
        out.tools.push_back(scoped ? it->second : tool);
    }
    std::sort(out.tools.begin(), out.tools.end(),
              [](const llm::ToolDefinition& a, const llm::ToolDefinition& b) {
                  return a.name < b.name;
              });
    return out;
}

llm::ChatRequest RequestBuilder::BuildChatRequest() const {
    llm::ChatRequest request;
    // Sized first: the count refreshes the cache, which would replace one
    // bound here.
    const std::optional<std::int64_t> input_tokens = NextRequestInputTokens();
    const Cache& cache = EnsureCache();
    request.system = cache.value.system;
    request.tools = cache.value.tools;
    request.messages = working_.messages();
    request.should_abort = is_cancelled_;
    request.model = preset_.provider.model_name;
    request.parameters = preset_.parameters;
    // An unknown size clamps nothing, like an unknown window.
    request.max_tokens =
        input_tokens ? FitOutputCap(preset_.max_tokens, preset_.context_window_tokens, *input_tokens)
                     : preset_.max_tokens;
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

FixedPart RequestBuilder::Fixed() const {
    const Cache& cache = EnsureCache();
    return FixedPart{cache.value.system, cache.value.tools, cache.version};
}

// Counted FROM the same cached system/tools BuildChatRequest uses -- system
// prompt, project context and tools array included -- rather than alongside
// it, so the two cannot drift: a /agent switch, a project-context load or an
// allowed-tools change invalidate the one cache both read, and its version
// tells the meter its count of the old one is stale.
std::optional<std::int64_t> RequestBuilder::ContextTokens(std::optional<std::int64_t> limit) const {
    return meter_.RequestTokens(Fixed(), LimitOr(limit));
}

// A decision that names no limit of its own is judged against the window.
std::optional<std::int64_t> RequestBuilder::LimitOr(std::optional<std::int64_t> limit) const {
    return limit ? limit : preset_.context_window_tokens;
}

// Anchored to the last report, the count already starts from it: the
// occupancy would add that request's output, reasoning the next one may not
// carry. Otherwise the larger of the count and the last report: the count
// can undercount, the occupancy lags a round. With no count the report
// alone; with neither, unknown.
std::optional<std::int64_t> RequestBuilder::NextRequestInputTokens(
    std::optional<std::int64_t> limit) const {
    const std::int64_t reported = tokens_.last_occupancy();
    if (const auto measured = meter_.Measure(Fixed(), LimitOr(limit)); measured.known) {
        return measured.calibrated ? measured.tokens : std::max(measured.tokens, reported);
    }
    if (reported > 0) return reported;
    return std::nullopt;
}

std::optional<int> RequestBuilder::NextRequestOutputCap() const {
    const auto input_tokens = NextRequestInputTokens();
    if (!input_tokens) return preset_.max_tokens;
    return FitOutputCap(preset_.max_tokens, preset_.context_window_tokens, *input_tokens);
}

std::optional<std::int64_t> RequestBuilder::FixedContextTokens() const {
    return meter_.FixedTokens(Fixed());
}

std::int64_t RequestBuilder::CompactionHeadroomTokens(std::int64_t window) {
    return std::max(kCompactionHeadroomMinTokens,
                    common::PercentOf(window, kCompactionHeadroomPercent));
}

std::optional<std::int64_t> RequestBuilder::ToolRoundRoomBytes() const {
    if (!preset_.context_window_tokens || *preset_.context_window_tokens <= 0) return std::nullopt;
    const std::int64_t window = *preset_.context_window_tokens;
    const auto occupancy = NextRequestInputTokens();
    if (!occupancy) return std::nullopt;
    const std::int64_t room = window - *occupancy - CompactionHeadroomTokens(window);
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

#pragma once

// Context contributors: plugins that PRE-FILL a session's system context.
//
// A contributor is asked when a session is built, in the SessionRegistry
// funnel every session passes through (top-level creation, resume, subagent
// spawn), and again when the session's preset changes (an /agent or /model
// switch, a child's task switch, /reload): its sections describe the preset. Its
// section joins the system-prompt tail with every other one -- AGENTS.md is
// itself a contributor (project-context, priority 0), and core adds the
// signal-channel section at kSignalContextPriority -- ordered by priority, and
// is FROZEN between those points: the request prefix the provider's prompt
// cache keys on never shifts within a preset's run, only where the preset
// switch already breaks it. A contributor whose content changed meanwhile is
// picked up at the next of them.
//
// Reachable from the plugin ABI:
// minimal_plugin_register_context_contributors(ContextContributorRegistry&) --
// see plugin_abi.h. The memory plugin's index is the first consumer; nothing
// here knows about it.
//
// CONTRACT for implementers:
//   - Contribute() runs SYNCHRONOUSLY on the session-creation path (a gRPC
//     handler or a subagent spawn) and on a live session's worker at a
//     preset change (/agent, /model, /reload, a child's task switch). Keep it cheap:
//     read local state, no network, no provider calls. It blocks the session
//     from starting, and the live session's next turn.
//   - Contribute, priority and max_bytes are called concurrently for
//     different sessions (from any creation thread and any live session's
//     worker), so all three must be
//     thread-safe.
//   - Throwing (from Contribute, priority or max_bytes) is contained: the
//     registry logs and skips that contributor.
//   - nullopt, or an empty body, contributes nothing (the normal state).
//   - The body is capped by settings.json context_contributors
//     .max_bytes_per_section, unless max_bytes() names the section's own cap
//     (which replaces it; 0 or less = uncapped); an over-budget body is cut at a
//     UTF-8 boundary with a visible marker. Budget your own content
//     (ContextRequest::section_max_bytes says the cap); the cut is a backstop.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/llm/context_section.hpp"
#include "minimal/config/context_contributor_settings.hpp"
#include "minimal/config/preset_state.hpp"
#include "minimal/agent/context_policy.hpp"
#include "minimal/tools/fwd.hpp"
#include "minimal/tools/permission_types.hpp"

namespace minimal::agent {

struct ContextRequest {
    std::string session_id;
    std::string launched_by_session_id;  // empty: nothing launched it
    std::filesystem::path project_root;
    std::string preset_name;  // the preset's key (AgentPreset::key)
    bool resume = false;

    // The permissions the session starts with, the ones its tool calls will
    // meet: the run mode, the preset's resolved rules and model bindings, and
    // the permission keys of the tools the preset offers -- the request's
    // tools array as OfferedToolDefinitions builds it, so a section may name
    // a tool only if it is here (the array also carries the live tool-source
    // groups' tools, which come and go with their source, and the compaction
    // strategies' tools, which only a summarizer request may call; neither
    // is listed) -- with the sibling keys of each one's
    // write and read rules (bash's `bash_redirect`, `bash_read`) after it, plus, for each tool-source group
    // the preset names whose tools a bound model governs (`mcp__github__`),
    // the group's prefix: its tools come and go with the source, its model's
    // rules do not. Borrowed for the
    // call. `permissions_narrowed`: an operator-only floor (a project preset)
    // may deny more than these rules say.
    tools::PermissionRunMode run_mode = tools::PermissionRunMode::Normal;
    const tools::PermissionPolicy* permission_policy = nullptr;
    const tools::PermissionModels* permission_models = nullptr;
    std::vector<std::string> tool_keys;
    bool permissions_narrowed = false;
    // The state the session's preset bound for THIS contributor's plugin
    // (config/preset_state.hpp), set by the registry per contributor: a
    // plugin whose tools read their state at each call (ToolContext::
    // preset_state) describes them by the same state here. Borrowed for the
    // call; null when it bound none.
    const void* preset_state = nullptr;

    // The byte cap core applies to THIS contributor's body (its max_bytes()
    // or the operator's max_bytes_per_section; 0 or less = uncapped), set by
    // the registry per contributor -- so a contributor that lists items can
    // end on a whole one instead of meeting core's cut.
    std::int64_t section_max_bytes = 0;
};

// What a contributor supplies -- title, body, and source for text it did not
// write -- and core's frame for it (minimal/llm/context_section.hpp).
using llm::ContextSection;
using llm::RenderContextSection;

// Where sections land in the session's context tail: ascending priority, 0
// first; equal priorities keep registration (plugins.json load) order. Core's
// own signal-channel instructions sit at kSignalContextPriority; plugins
// default to kDefaultContextPriority (both in agent/context_policy.hpp).

class ContextContributor {
public:
    virtual ~ContextContributor() = default;
    virtual std::optional<ContextSection> Contribute(const ContextRequest& request) = 0;
    virtual int priority() const { return kDefaultContextPriority; }
    // This section's own size cap in bytes (0 or less = uncapped), replacing the
    // operator's generic max_bytes_per_section -- for a contributor whose
    // size is configured where it is defined (project-context's max_bytes).
    // nullopt: the generic cap applies.
    virtual std::optional<std::int64_t> max_bytes() const { return std::nullopt; }
};

// One rendered section and where it goes.
struct RenderedContextSection {
    int priority = kDefaultContextPriority;
    std::string text;
};

// Joins sections in priority order (stable), "\n\n" between them.
std::string JoinContextSections(std::vector<RenderedContextSection> sections);

// settings.json context_contributors: {max_bytes_per_section}. A plugin's
// sections are turned off by disabling the plugin.
using ContextContributorSettings = config::ContextContributorSettings;
// A preset's narrowing of the registered contributors' sections
// (AgentPreset::context_contributors).
using ContextContributorSelection = config::ContextContributorSelection;

// Additive: every plugin may register any number of contributors. Sections
// render by declared priority, then registration order (plugins.json load
// order) -- deterministic either way, the prompt-cache argument.
class ContextContributorRegistry {
public:
    explicit ContextContributorRegistry(common::Logger& logger);

    ContextContributorRegistry(const ContextContributorRegistry&) = delete;
    ContextContributorRegistry& operator=(const ContextContributorRegistry&) = delete;

    // Attribution window, the loader's shape for tools/commands: every
    // contributor registered while it is open belongs to `plugin_name`, which
    // is what a preset's selection matches and what a failure log names.
    void SetAttribution(std::string plugin_name);
    void ClearAttribution();

    // Startup-only in production (plugin load). A contributor registered
    // outside an attribution window is attributed to "core".
    void Register(std::shared_ptr<ContextContributor> contributor);

    // Registration-time rollback for a plugin whose hook threw. Safe only
    // before any session exists.
    void RemoveByAttribution(std::string plugin_name);
    std::size_t CountOwnedBy(const std::string& plugin_name) const;
    std::size_t count() const;

    void Configure(ContextContributorSettings settings);

    // Every enabled contributor's section, rendered, in registration order
    // with its priority (the caller merges in core sections and orders).
    // Enabled = allowed by the session's preset `selection`; a name the selection lists that no registered
    // contributor carries is logged (a typo, or the plugin is not running).
    // `states` is the preset's plugin states, each contributor handed its
    // own plugin's from it (ContextRequest::preset_state); null: none.
    std::vector<RenderedContextSection> RenderSections(
        const ContextRequest& request, const ContextContributorSelection& selection = {},
        const config::PresetStates* states = nullptr) const;
    // RenderSections, ordered and joined; "" when none contributed.
    std::string Render(const ContextRequest& request,
                       const ContextContributorSelection& selection = {},
                       const config::PresetStates* states = nullptr) const;
    // Core's own section (the signal-channel instructions), capped by the
    // operator's max_bytes_per_section and framed like a contributor's: its
    // text can come from outside too (an MCP channel's instructions).
    RenderedContextSection RenderCoreSection(int priority, ContextSection section,
                                             const std::string& session_id) const;

private:
    // Cuts an over-cap body at a UTF-8 boundary, with a marker; 0 = uncapped.
    void CapBody(ContextSection& section, std::int64_t cap, const std::string& session_id,
                 const std::string& owner) const;

    struct Entry {
        std::string plugin;
        std::shared_ptr<ContextContributor> contributor;
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::string attribution_;
    ContextContributorSettings settings_;
    common::Logger& logger_;
};

}  // namespace minimal::agent

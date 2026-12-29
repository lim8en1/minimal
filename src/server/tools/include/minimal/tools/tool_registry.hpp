#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "minimal/llm/types.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::tools {

// Tool-source-agnostic by construction: built-in, plugin-registered, and
// dynamically discovered tools all end up here indistinguishably. Register()
// takes built-ins and plugin tools. DYNAMIC tools (a plugin's tool source --
// the MCP plugin's servers) live in a namespace the plugin RESERVED
// (ReserveNamespace, e.g. "mcp__"), grouped per member ("mcp__<server>__"),
// and arrive ONLY through ReplaceGroupTools(). Register() refuses names in
// another plugin's reserved namespace (core and the test harness register
// unattributed).
//
// Concurrency: startup registration (Register/ApplyAliases/SetPermissionKeys/
// ReserveNamespace) is single-threaded and completes before any session
// exists. Once group tools can be REPLACED at runtime (a server process
// restarting and re-discovering), reads from session workers overlap writes
// for the first time -- so all map access goes through the mutex below. Startup mutators
// take the exclusive lock too, serially and before serving, which costs
// nothing and keeps the rules uniform.
class ToolRegistry {
public:
    // A duplicate name does NOT overwrite: the first registration keeps the map
    // slot, the later one is held in a shadowed list. Destroying it here -- as
    // insert_or_assign did -- made a collision silent and unfixable by aliasing:
    // by the time an alias could rename the second registrant, the first object
    // was already gone. Shadowed tools are never served (the collision is fatal
    // upstream) but they survive long enough to be renamed or diagnosed.
    void Register(std::unique_ptr<Tool> tool);

    // The second half of startup registration, called ONCE after every plugin
    // and core built-in has registered, before any session exists: resolves each
    // aliased tool's surface name (its plugins.json alias, else its original)
    // and re-keys it in the map, wrapping it so spec() advertises the surface.
    // A shadowed duplicate whose name the aliases vacated takes that name.
    // A tool whose surface is already taken stays shadowed -- ResolveRegistrationNames()
    // reports that as a fatal collision and the process exits before serving, so
    // which object holds the slot is moot. Late registrations after this call
    // (MCP tools) insert directly: their mcp__ namespacing cannot collide and no
    // alias applies to them.
    void ApplyAliases(const std::map<std::string, std::string>& aliases);

    // Registry-wide ownership is std::shared_ptr: ToolExecutor::Run holds the
    // Find() result across a blocking permission check and the execute() call
    // itself -- a permission Ask can wait minutes on a human -- while a
    // concurrent MCP replacement swaps the map. The shared reference is what
    // keeps an in-flight tool object alive; there is no retired list to reason
    // about.
    std::shared_ptr<Tool> Find(std::string_view name) const;

    // Returns definitions for the allowed subset, SORTED BY NAME.
    //
    // The sort is not cosmetic. `tools` sits at the very front of the serialized
    // prefix providers cache on, and this is rebuilt every turn (MCP liveness
    // and /agent can change the set), so unstable ordering would silently
    // destroy prompt-cache hits on every turn -- visible only as cost and
    // latency, never as an error.
    //
    // `allowed` containing a single "*" means every registered tool.
    std::vector<llm::ToolDefinition> DefinitionsFor(const std::vector<std::string>& allowed) const;

    // Definitions for the tools of exactly these groups, sorted like
    // DefinitionsFor (one request prefix, one cache). The caller -- the agent
    // loop -- passes the allowed-AND-active groups its session resolved
    // through the tool sources; groups not in the list contribute nothing,
    // which is how a dead or de-scoped member's tools vanish from the
    // model's view.
    // Bumped by every mutation (register, removal, aliasing, namespace
    // reservation, permission keys, group replacement). Readers that cache
    // what DefinitionsFor/DefinitionsForGroups returned (RequestBuilder)
    // compare it to tell "unchanged" from "rebuild". Tool specs themselves
    // are immutable after construction, so this covers every input.
    std::uint64_t generation() const { return generation_.load(std::memory_order_acquire); }

    std::vector<llm::ToolDefinition> DefinitionsForGroups(
        const std::vector<std::string>& groups) const;

    // --- Reserved namespaces and tool groups --------------------------------
    //
    // Reserves a tool-name prefix for the attributed plugin (or core, when
    // unattributed): only its own ReplaceGroupTools may publish names there,
    // Register() refuses them from anyone else, and DefinitionsFor() never
    // lists them. Startup only. False (logged) for an empty prefix or one
    // overlapping an existing reservation in either direction.
    bool ReserveNamespace(std::string prefix);

    // True when `name` falls inside any reserved namespace.
    bool IsReserved(std::string_view name) const;

    // The group that published the tool `name` (ReplaceGroupTools), or
    // nullopt for a tool no group published.
    std::optional<std::string> GroupOf(std::string_view name) const;

    // The owner of the reserved namespace `name` falls in -- a plugin name,
    // or empty for core -- or nullopt when it falls in none.
    std::optional<std::string> ReservedOwnerOf(std::string_view name) const;

    // The plugin that registered the tool with this PERMISSION key (its
    // reserved namespace's owner for a group tool); empty for core's own
    // tools and for names nobody registered.
    std::string PluginOf(std::string_view permission_key) const;

    // The permission key of `sibling`, a rule of the same plugin as the tool
    // keyed `permission_key` (a Tool::write_rule answer): qualified
    // ("plugin.name") when name resolution keyed this plugin's copy so (it
    // was aliased away from a contested name), bare otherwise -- as the
    // policy keys it (PermissionModelRegistry::BuildPolicy). A rule no tool
    // is named after is always bare.
    std::string SiblingKey(std::string_view permission_key, std::string_view sibling) const;

    std::size_t size() const {
        const std::shared_lock<std::shared_mutex> lock(mutex_);  // ReplaceGroupTools runs live
        return tools_.size();
    }

    // --- Attribution, for collision reporting -------------------------------
    //
    // name resolution's three-naming-levels rule needs (plugin, original_name)
    // pairs, but Register() has no idea who is calling. The loader opens a
    // scoped window around each plugin's registration callback so every name
    // that arrives inside it is attributed to that plugin.
    //
    // This is deliberately not thread-safe, and does not need to be: plugin
    // loading is single-threaded and completes before any session exists. The
    // pattern would be unsound anywhere later in the process lifetime.
    void SetAttribution(std::string plugin_name) { attribution_ = std::move(plugin_name); }
    void ClearAttribution() { attribution_.clear(); }

    struct Attribution {
        std::string plugin_name;  // empty for built-ins registered by core itself
        std::string tool_name;
    };
    const std::vector<Attribution>& attributions() const { return attributions_; }

    // --- Per-preset tool_config namespaces ----------------------------------
    //
    // What config_namespace() each registered (non-MCP) tool claims, with the
    // plugin that claimed it. The sanity check consumes both halves: owners for
    // the "unclaimed tool_config key" warning, collisions for the fatal
    // "two plugins claim one namespace" -- the name resolution discipline one
    // level up. Multiple tools of ONE plugin sharing a namespace is normal
    // (deduped here); a namespace claimed by a core built-in (empty plugin
    // attribution) is likewise folded under "".
    struct ConfigNamespaceCollision {
        std::string ns;
        std::string first_plugin;
        std::string second_plugin;
    };
    struct ConfigNamespaceReport {
        std::map<std::string, std::string> owners;  // namespace -> first claiming plugin
        std::vector<ConfigNamespaceCollision> collisions;
    };
    ConfigNamespaceReport ConfigNamespaces() const;

    // --- Structural tool-name queries ---------------------------------------
    //
    // Every LIVE (non-shadowed, non-MCP) tool's permission key, sorted and
    // deduped. For callers that need "is this string an actual registered
    // tool" structurally -- a renamed/aliased/third-party tool answers
    // correctly here, unlike a fixed literal name list.
    std::vector<std::string> PermissionKeys() const;

    // plugin name -> the permission keys of its live tools, for presets'
    // `plugins:` groups. Every plugin that registered a tool appears (an
    // empty list when none is live); group (MCP) tools and core built-ins
    // never do.
    std::map<std::string, std::vector<std::string>> PermissionKeysByPlugin() const;

    // Startup rollback for a plugin whose registration threw: removes every
    // tool -- and its attribution/owner entries -- attributed to `plugin_name`.
    // Valid ONLY before ApplyAliases and before any session exists: aliases
    // re-key the map by surface name, so attribution matching (original names)
    // is only sound before it runs, and no executor can hold a Find() result
    // yet, so dropping the shared_ptr here frees the tool outright.
    void RemoveByAttribution(std::string plugin_name);

    // --- Permission keys ------------------------------------------------------
    //
    // surface_name -> the NON-alias key permission rules / preset tools may
    // reference (bare original name when unambiguous, "plugin.original_name"
    // when two plugins provide it -- see name resolution). Populated once at
    // startup from ResolveRegistrationNames(), before any session exists.
    void SetPermissionKeys(std::unordered_map<std::string, std::string> keys);

    // Falls back to the name itself when no resolution entry exists: that is the
    // case for MCP tools (registered after startup) and, for every unaliased
    // tool, the key IS the name -- so the fallback is correct, not accidental.
    std::string_view PermissionKeyFor(std::string_view surface_name) const;

    // The name the tool declared itself under, for a tool ApplyAliases renamed;
    // `surface_name` itself otherwise. What a plugin-side key on the tool --
    // a preset definition builder's tool name -- is written against.
    std::string OriginalNameFor(std::string_view surface_name) const;

    // --- Tool references (tool_references.hpp) -------------------------------
    //
    // A reference names a tool by the name it DECLARED (optionally qualified
    // by its plugin); these render it as the surface name the model calls.
    // An unqualified name means the declaring tool's own plugin's tool first,
    // else the one live tool declaring it; none or several render the plain
    // name. Only registered, attributed tools are referable: group (MCP)
    // tools have no declared name apart from their surface.

    // `text` as written by the tool the model calls `declaring_surface`.
    std::string ResolveToolReferences(std::string_view text,
                                      std::string_view declaring_surface) const;

    // Each definition's description and every "description" string inside
    // its input_schema, each as written by the definition's own tool.
    // OfferedToolDefinitions runs every definition a request offers through
    // this -- static and preset-scoped alike -- after the override lookup,
    // so a preset builder writes references exactly like a static spec.
    void ResolveToolReferences(std::vector<llm::ToolDefinition>& definitions) const;

    // A reference in a live tool's definition that renders as a plain name.
    // `claimants` are the plugins declaring the name when several do (an
    // alias resolved the collision, and the reference names neither plugin);
    // empty when no live tool declares it -- often a companion plugin that is
    // simply not loaded, which the description's wording already allows for.
    struct UnresolvedToolReference {
        std::string tool;       // surface name of the tool whose text holds it
        std::string reference;  // as written, e.g. "{tool:bash}"
        std::vector<std::string> claimants;
    };
    // For the startup log, once every tool has registered. Static definitions
    // only: a preset-scoped one is built per preset and resolves the same way.
    std::vector<UnresolvedToolReference> UnresolvedToolReferences() const;

    // --- Read roots ------------------------------------------------------------
    //
    // Directories outside a project that hold a plugin's own content, which
    // the model is pointed at and reads by path (a file the plugin loaded
    // says where its siblings are). A rule that only reads its path
    // (ToolRule::reads_only) is not held to the `out_of_workdir` default
    // mode there; the rule's patterns -- an operator's deny or ask -- still
    // decide, and writes are never affected. The source is asked with the
    // session's project root, so a plugin answers project-local directories
    // only for a project it trusts. Registered during the plugin's
    // registration window and attributed like Register(): a plugin that is
    // not loaded contributes nothing, and RemoveByAttribution drops a failed
    // plugin's source. Registered at startup only; the source itself is
    // called for every call that reads outside the project, from session
    // workers at once, so it must be cheap and thread-safe.
    using ReadRootsSource =
        std::function<std::vector<std::filesystem::path>(const std::filesystem::path&)>;
    void AddReadRoots(ReadRootsSource source);

    // Every source's roots for `project_root`, canonical and de-duplicated:
    // two plugins may name the same directory, and it counts once. How
    // broad a root is, is the plugin's business (docs/PLUGINS.md discourages
    // a broad one). A relative root is a bug and is dropped, logged once
    // naming its plugin; a source that throws contributes nothing (logged).
    std::vector<std::filesystem::path> ReadRootsFor(const std::filesystem::path& project_root) const;

    // Registers or replaces the tool set of one GROUP -- a name prefix inside
    // a reserved namespace ("mcp__<server>__") -- atomically from the
    // readers' point of view: after this returns, Find/DefinitionsForGroups
    // see exactly the new set. Called at discovery time and again on
    // re-discovery (a server process restarted); reserved namespacing cannot
    // collide with Register()ed tools, so this bypasses attribution, aliasing
    // and the shadowed list entirely. A group outside every reserved
    // namespace is refused (logged).
    //
    // Replaced tools are NOT freed here: they leave the map, but an executor
    // that already holds the shared_ptr from Find() keeps the object alive
    // until its invocation finishes. A tool whose name is not under `group`
    // is refused -- destroyed outright, since it was never Find-able and no
    // executor can hold it: this entry point owns exactly one group. Within
    // the batch, the FIRST registration of a name wins, matching Register()'s
    // rule.
    void ReplaceGroupTools(const std::string& group, std::vector<std::unique_ptr<Tool>> tools);

private:
    // Locking discipline: every tools_/permission_keys_ access holds mutex_.
    // This helper is the lock-free inner half of PermissionKeyFor, so
    // DefinitionsFor can scan under ONE shared acquisition instead of nesting
    // a second one (undefined for shared_mutex).
    std::string_view PermissionKeyForUnlocked(std::string_view surface_name) const {
        if (auto it = permission_keys_.find(std::string(surface_name)); it != permission_keys_.end()) {
            return it->second;
        }
        return surface_name;
    }

    struct ReservedNamespace {
        std::string prefix;
        std::string owner;  // plugin name; empty for core
    };
    const ReservedNamespace* ReservedNamespaceOfUnlocked(std::string_view name) const;

    // One live attributed tool, as a reference can name it.
    struct DeclaredName {
        std::string plugin;   // empty for core
        std::string name;     // as declared
        std::string surface;  // as the model calls it
    };
    std::vector<DeclaredName> DeclaredNamesUnlocked() const;

    struct Pending {
        Attribution attr;  // the attribution entry this object belongs to
        std::shared_ptr<Tool> tool;
    };

    std::unordered_map<std::string, std::shared_ptr<Tool>> tools_;
    std::vector<Pending> shadowed_;  // duplicate names, held not destroyed
    std::string attribution_;
    std::vector<Attribution> attributions_;
    // Parallel to attributions_: the object each entry refers to. Raw and
    // non-owning: ApplyAliases only matches against tools still in tools_ or
    // shadowed_, which keep them alive. Group tools never register through
    // Register(), so these never dangle via ReplaceGroupTools (which erases
    // only group-owned names, none of which are attributed).
    std::vector<Tool*> owners_;
    std::unordered_map<std::string, std::string> permission_keys_;
    // Surface name -> declared name, one entry per tool ApplyAliases renamed.
    std::unordered_map<std::string, std::string> original_names_;
    // The same renames keyed by the renamed object (an owners_ entry): which
    // attribution a surface belongs to, exact even when two plugins declared
    // the name (DeclaredNamesUnlocked).
    std::unordered_map<const Tool*, std::string> alias_surfaces_;
    // Tool name -> the group that published it. The authority for
    // ReplaceGroupTools retirement and DefinitionsForGroups: parsed names are
    // ambiguous ("a_" vs "a" + "_x" tool), prefixes wipe superset groups, but
    // the recording group is exact. Guarded by mutex_.
    std::unordered_map<std::string, std::string> group_owners_;
    std::vector<ReservedNamespace> namespaces_;  // guarded by mutex_
    struct ReadRootSource {
        std::string plugin;  // the attribution; empty for core
        ReadRootsSource source;
    };
    std::vector<ReadRootSource> read_roots_;  // guarded by mutex_
    // What ReadRootsFor already warned about ("plugin\0root"), so a dropped
    // root is logged once, not per call.
    mutable std::mutex refused_mutex_;
    mutable std::set<std::string> refused_roots_;
    bool aliases_applied_ = false;

    // mutable: readers are const and run on session workers; startup and MCP
    // replacement are the writers.
    mutable std::shared_mutex mutex_;
    // Bumped under mutex_ by every writer (see generation()); read lock-free.
    std::atomic<std::uint64_t> generation_{0};
};

// Whether `absolute` (canonical) is one of `roots` (ReadRootsFor) or lies
// under one.
bool InReadRoot(const std::filesystem::path& absolute,
                const std::vector<std::filesystem::path>& roots);

}  // namespace minimal::tools

#include "minimal/tools/tool_registry.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <tuple>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/tools/aliased_tool.hpp"
#include "minimal/tools/tool_references.hpp"

namespace minimal::tools {

void ToolRegistry::Register(std::unique_ptr<Tool> tool) {
    if (!tool) return;
    const std::string name = tool->spec().name;
    // A reserved namespace belongs to the plugin that reserved it: its tool
    // groups are published through ReplaceGroupTools, and its permission
    // model claims those names. ANOTHER plugin registering such a name --
    // "mcp__shell" -- would ride that model and inherit decisions meant for
    // a group that does not exist, so attributed registrations from anyone
    // but the owner are refused. Core built-ins (and the test harness, which
    // registers fake group tools with empty attribution) keep access: they
    // are the process's own code, not loadable input. DefinitionsFor()'s
    // skip below stays as defense in depth.
    if (!attribution_.empty()) {
        const std::lock_guard<std::shared_mutex> lock(mutex_);
        if (const auto* ns = ReservedNamespaceOfUnlocked(name);
            ns != nullptr && ns->owner != attribution_) {
            common::DefaultLogger().warn(
                "plugin '{}': tool '{}' registration refused -- the '{}' prefix is reserved by "
                "{}",
                attribution_, name, ns->prefix,
                ns->owner.empty() ? std::string("core") : "plugin '" + ns->owner + "'");
            return;
        }
    }
    std::shared_ptr<Tool> shared = std::move(tool);
    // First registration owns the map slot, always -- before AND after alias
    // application. The post-alias branch once used insert_or_assign, which made
    // a late-registered duplicate silently shadowed or been shadowed; first-wins matches the pre-alias rule
    // and parks the loser where the collision diagnostics can still see it.
    //
    // The attribution/owner parallel arrays are recorded under the same lock as
    // the map: push_backs outside it raced a concurrent Register's resize, and
    // every other access to these arrays already goes through mutex_.
    const std::lock_guard<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()
    // Recorded even when the name is a duplicate: collision detection needs both
    // sides to name them in its diagnostic.
    attributions_.push_back(Attribution{attribution_, name});
    owners_.push_back(shared.get());
    if (tools_.count(name)) {
        shadowed_.push_back(Pending{attributions_.back(), std::move(shared)});
    } else {
        tools_.emplace(name, std::move(shared));
    }
}

void ToolRegistry::RemoveByAttribution(std::string plugin_name) {
    // Pre-alias, pre-serving rollback only -- see the header. owners_ parallels
    // attributions_, so both compact together; tools_ and shadowed_ drop the
    // entries whose OBJECT (not name) belonged to the plugin, which stays
    // exact even across shadowed duplicate names.
    const std::lock_guard<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()
    std::set<const Tool*> doomed;
    std::size_t out = 0;
    for (std::size_t i = 0; i < attributions_.size(); ++i) {
        if (attributions_[i].plugin_name == plugin_name) {
            doomed.insert(owners_[i]);
            continue;
        }
        // Never self-move: a moved-from string is left empty, and every entry
        // ahead of the first removed one sits at out == i -- the rollback of
        // one plugin used to blank the names of the plugins loaded before it.
        if (out != i) {
            attributions_[out] = std::move(attributions_[i]);
            owners_[out] = owners_[i];
        }
        ++out;
    }
    attributions_.resize(out);
    owners_.resize(out);
    std::erase_if(read_roots_,
                  [&](const ReadRootSource& entry) { return entry.plugin == plugin_name; });
    // Its reservations too: left behind, IsReserved and ReservedOwnerOf kept
    // naming an unloaded plugin, and a later plugin could not take the prefix.
    std::erase_if(namespaces_,
                  [&](const ReservedNamespace& ns) { return ns.owner == plugin_name; });
    for (auto it = tools_.begin(); it != tools_.end();) {
        if (doomed.count(it->second.get()) != 0) it = tools_.erase(it);
        else ++it;
    }
    for (auto it = shadowed_.begin(); it != shadowed_.end();) {
        if (doomed.count(it->tool.get()) != 0) it = shadowed_.erase(it);
        else ++it;
    }
}

void ToolRegistry::AddReadRoots(ReadRootsSource source) {
    if (!source) return;
    const std::lock_guard<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()
    read_roots_.push_back({attribution_, std::move(source)});
}

namespace {

// `path` is `root` or lies under it (both lexically normal and absolute).
// An empty component -- a trailing separator on either -- names nothing.
bool IsWithin(const std::filesystem::path& path, const std::filesystem::path& root) {
    auto p = path.begin();
    for (const auto& component : root) {
        if (component.empty()) continue;
        while (p != path.end() && p->empty()) ++p;
        if (p == path.end() || *p != component) return false;
        ++p;
    }
    return true;
}

}  // namespace

std::vector<std::filesystem::path> ToolRegistry::ReadRootsFor(
    const std::filesystem::path& project_root) const {
    std::vector<ReadRootSource> sources;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        sources = read_roots_;
    }
    if (sources.empty()) return {};
    std::error_code ec;
    const auto refuse = [this](const std::string& plugin, const std::filesystem::path& root,
                               std::string_view why) {
        const std::lock_guard<std::mutex> lock(refused_mutex_);
        if (!refused_roots_.insert(plugin + '\0' + root.string() + '\0' + std::string(why))
                 .second) {
            return;
        }
        common::DefaultLogger().warn("plugin '{}': read root '{}' ignored -- {}", plugin,
                                     root.string(), why);
    };
    std::vector<std::filesystem::path> out;
    for (const auto& entry : sources) {
        std::vector<std::filesystem::path> roots;
        try {
            roots = entry.source(project_root);
        } catch (const std::exception& e) {
            refuse(entry.plugin, "", std::string("its source failed: ") + e.what());
            continue;
        } catch (...) {
            refuse(entry.plugin, "", "its source failed");
            continue;
        }
        for (const auto& root : roots) {
            if (root.empty() || !root.is_absolute()) {
                refuse(entry.plugin, root, "not an absolute path");
                continue;
            }
            std::filesystem::path canonical = std::filesystem::weakly_canonical(root, ec);
            if (ec) {
                ec.clear();
                canonical = root.lexically_normal();
            }
            // `/x/` and `/x` are one directory.
            if (!canonical.has_filename() && canonical != canonical.root_path()) {
                canonical = canonical.parent_path();
            }
            // Overlaps are expected (two plugins naming one directory): once each.
            if (std::find(out.begin(), out.end(), canonical) == out.end()) {
                out.push_back(std::move(canonical));
            }
        }
    }
    return out;
}

bool InReadRoot(const std::filesystem::path& absolute,
                const std::vector<std::filesystem::path>& roots) {
    return std::any_of(roots.begin(), roots.end(),
                       [&](const std::filesystem::path& root) { return IsWithin(absolute, root); });
}

ToolRegistry::ConfigNamespaceReport ToolRegistry::ConfigNamespaces() const {
    // Startup-only consumption (the sanity check, before serving), but the
    // uniform locking rule stands: every access to the attribution parallel
    // arrays goes through mutex_.
    std::shared_lock<std::shared_mutex> lock(mutex_);
    ConfigNamespaceReport report;
    std::set<std::pair<std::string, std::string>> seen_collisions;  // {ns, second_plugin}
    for (std::size_t i = 0; i < attributions_.size(); ++i) {
        const Tool* owner = owners_[i];
        if (!owner) continue;
        const std::string_view ns = owner->config_namespace();
        if (ns.empty()) continue;
        const auto inserted =
            report.owners.emplace(std::string(ns), attributions_[i].plugin_name);
        if (!inserted.second && inserted.first->second != attributions_[i].plugin_name) {
            // Same-plugin duplicates are normal (one plugin, several tools, one
            // namespace); only a CROSS-plugin claim is a collision, and the
            // first two claimants name the diagnostic. Several tools of the
            // second plugin claiming the same namespace must not produce
            // duplicate findings.
            if (seen_collisions.emplace(std::string(ns), attributions_[i].plugin_name).second) {
                report.collisions.push_back(
                    {std::string(ns), inserted.first->second, attributions_[i].plugin_name});
            }
        }
    }
    return report;
}

std::vector<std::string> ToolRegistry::PermissionKeys() const {
    // Iterates tools_, not owners_/attributions_: those two parallel arrays
    // also carry shadowed duplicates (see ConfigNamespaces above), which never
    // serve and would misrepresent the live, addressable tool set. tools_ is
    // keyed by SURFACE name (post-ApplyAliases), so PermissionKeyForUnlocked
    // resolves exactly the vocabulary PermissionPolicy::mode_for() matches.
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<std::string> keys;
    keys.reserve(tools_.size());
    for (const auto& [name, tool] : tools_) {
        if (group_owners_.count(name)) continue;
        keys.push_back(std::string(PermissionKeyForUnlocked(name)));
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

std::map<std::string, std::vector<std::string>> ToolRegistry::PermissionKeysByPlugin() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    // The live key set, exactly as PermissionKeys() computes it. A plugin's
    // tool answers to "plugin.name" when name resolution qualified it (two
    // plugins provide the name), else to the bare name -- matching keys
    // rather than objects keeps an aliased (wrapped) tool attributed.
    std::set<std::string> live;
    for (const auto& [name, tool] : tools_) {
        if (group_owners_.count(name)) continue;
        live.emplace(PermissionKeyForUnlocked(name));
    }
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& attr : attributions_) {
        if (attr.plugin_name.empty()) continue;  // core built-ins belong to no plugin
        auto& keys = out[attr.plugin_name];
        if (const auto qualified = attr.plugin_name + "." + attr.tool_name; live.count(qualified)) {
            keys.push_back(qualified);
        } else if (live.count(attr.tool_name)) {
            keys.push_back(attr.tool_name);
        }
    }
    for (auto& [plugin, keys] : out) {
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    }
    return out;
}

void ToolRegistry::ApplyAliases(const std::map<std::string, std::string>& aliases) {
    // Startup-only: exclusive for the whole body. It manipulates tools_ and
    // shadowed_ directly and must not overlap a runtime MCP replacement.
    std::unique_lock<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()

    // Every aliased tool is detached before any is placed. Placing as it went,
    // a chain or swap (P.a -> b while Q.b -> c) found b still occupied by Q.b
    // and parked P.a for good: the final surfaces do not collide, so nothing
    // reported it and the tool silently disappeared.
    struct Move {
        std::size_t index;  // into attributions_/owners_
        std::shared_ptr<Tool> tool;
        std::string surface;
    };
    std::vector<Move> moves;
    for (std::size_t i = 0; i < attributions_.size(); ++i) {
        const auto& attr = attributions_[i];
        // Core's own tools are never aliased (RouteAliases reports such a
        // key): renaming the reservation would hide the collision a plugin
        // tool of that name must meet.
        if (attr.plugin_name.empty()) continue;
        const auto alias = aliases.find(attr.plugin_name + "." + attr.tool_name);
        if (alias == aliases.end()) continue;  // no alias: stays under its original name

        // Detach the object this attribution refers to, from wherever it lives.
        std::shared_ptr<Tool> detached;
        const Tool* owner = owners_[i];
        if (auto map_it = tools_.find(attr.tool_name);
            map_it != tools_.end() && map_it->second.get() == owner) {
            detached = std::move(map_it->second);
            tools_.erase(map_it);
        } else {
            for (auto it = shadowed_.begin(); it != shadowed_.end(); ++it) {
                if (it->tool.get() == owner) {
                    detached = std::move(it->tool);
                    shadowed_.erase(it);
                    break;
                }
            }
        }
        if (!detached) continue;  // unreachable: the registry owns every registered tool
        moves.push_back(Move{i, std::move(detached), alias->second});
    }

    // A name every other claimant was aliased away from belongs to the
    // claimant left on it: name resolution keys that one bare and reports no
    // collision, so it has to be served -- not stay parked behind a tool that
    // has moved.
    for (auto it = shadowed_.begin(); it != shadowed_.end();) {
        if (tools_.count(it->attr.tool_name) == 0) {
            tools_.emplace(it->attr.tool_name, std::move(it->tool));
            it = shadowed_.erase(it);
        } else {
            ++it;
        }
    }

    for (auto& move : moves) {
        const Tool* owner = owners_[move.index];
        // Surface already taken: park it and let the collision check report
        // it -- a fatal outcome, so which object holds the slot is moot.
        if (tools_.count(move.surface)) {
            shadowed_.push_back(Pending{attributions_[move.index], std::move(move.tool)});
            continue;
        }
        alias_surfaces_.emplace(owner, move.surface);
        original_names_.emplace(move.surface, attributions_[move.index].tool_name);
        tools_.emplace(move.surface,
                       std::make_unique<AliasedTool>(std::move(move.tool), move.surface));
    }
    aliases_applied_ = true;
}

std::shared_ptr<Tool> ToolRegistry::Find(std::string_view name) const {
    // The shared_ptr copy IS the lifetime guarantee: ToolExecutor::Run holds
    // it across the permission check and execute() itself, without holding
    // this lock, and remains safe even while a concurrent ReplaceMcpTools
    // removes the entry from the map under it.
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = tools_.find(std::string(name));
    return it == tools_.end() ? nullptr : it->second;
}

std::vector<llm::ToolDefinition> ToolRegistry::DefinitionsFor(
        const std::vector<std::string>& allowed) const {
    const bool allow_all =
        std::find(allowed.begin(), allowed.end(), "*") != allowed.end();

    // One shared acquisition for the whole scan. The permission-key lookup
    // inside the loop goes through the unlocked helper: nesting a second
    // shared_lock on this mutex is undefined (a queued writer between the two
    // acquisitions deadlocks the reader).
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<llm::ToolDefinition> out;
    out.reserve(allow_all ? tools_.size() : allowed.size());

    for (const auto& [name, tool] : tools_) {
        // Reserved-namespace (tool group) names are NEVER governed by
        // the preset's tools -- they belong to the preset's tool_sources and the
        // source's live set, and are added by DefinitionsForGroups(). Letting
        // "*" sweep them in here would advertise a dead or de-scoped group's
        // tools to the model.
        if (ReservedNamespaceOfUnlocked(name) != nullptr) continue;
        // Filter on the PERMISSION key, not the map key: preset tools never
        // references an alias (ARCHITECTURE.md, "Name collisions and aliases"),
        // so an aliased tool is addressed by its original/qualified name while
        // the model sees the surface name.
        const std::string_view key = PermissionKeyForUnlocked(name);
        if (!allow_all && std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            continue;
        }
        out.push_back(tool->spec().definition);
    }

    // Iteration order of an unordered_map is unspecified, so without this the
    // request prefix would differ run to run and defeat prompt caching.
    std::sort(out.begin(), out.end(),
              [](const llm::ToolDefinition& a, const llm::ToolDefinition& b) {
                  return a.name < b.name;
              });
    return out;
}

std::vector<llm::ToolDefinition> ToolRegistry::DefinitionsForGroups(
        const std::vector<std::string>& groups) const {
    if (groups.empty()) return {};
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<llm::ToolDefinition> out;
    // Matched on the RECORDING group, never on a name prefix: group "mcp__a__"
    // must not sweep in "mcp__a___x" of group "mcp__a_".
    for (const auto& [name, group] : group_owners_) {
        if (std::find(groups.begin(), groups.end(), group) == groups.end()) continue;
        if (const auto it = tools_.find(name); it != tools_.end()) {
            out.push_back(it->second->spec().definition);
        }
    }
    std::sort(out.begin(), out.end(),
              [](const llm::ToolDefinition& a, const llm::ToolDefinition& b) {
                  return a.name < b.name;
              });
    return out;
}

bool ToolRegistry::ReserveNamespace(std::string prefix) {
    const std::lock_guard<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()
    if (prefix.empty()) return false;
    for (const auto& ns : namespaces_) {
        // Overlap either way is a collision: one prefix inside another would
        // let the inner owner's group names ride the outer owner's model.
        if (ns.prefix.rfind(prefix, 0) == 0 || prefix.rfind(ns.prefix, 0) == 0) {
            common::DefaultLogger().warn(
                "tool namespace '{}' refused for {} -- it overlaps '{}' reserved by {}", prefix,
                attribution_.empty() ? std::string("core") : "plugin '" + attribution_ + "'",
                ns.prefix, ns.owner.empty() ? std::string("core") : "plugin '" + ns.owner + "'");
            return false;
        }
    }
    namespaces_.push_back(ReservedNamespace{std::move(prefix), attribution_});
    return true;
}

bool ToolRegistry::IsReserved(std::string_view name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return ReservedNamespaceOfUnlocked(name) != nullptr;
}

std::optional<std::string> ToolRegistry::ReservedOwnerOf(std::string_view name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto* ns = ReservedNamespaceOfUnlocked(name);
    return ns != nullptr ? std::optional<std::string>(ns->owner) : std::nullopt;
}

std::string ToolRegistry::PluginOf(std::string_view permission_key) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    // A contested name's permission key is qualified ("plugin.name").
    for (const auto& attribution : attributions_) {
        if (attribution.plugin_name + "." + attribution.tool_name == permission_key) {
            return attribution.plugin_name;
        }
    }
    // A bare key belongs to the claimant name resolution keyed bare. One that
    // was aliased away from a still-claimed name answers to its qualified
    // key, so the first registration of the name is not necessarily the
    // owner: the prompt and hook labels would name the wrong plugin.
    const auto keyed_qualified = [this](const std::string& qualified) {
        return std::any_of(permission_keys_.begin(), permission_keys_.end(),
                           [&](const auto& entry) { return entry.second == qualified; });
    };
    for (const auto& attribution : attributions_) {
        if (attribution.tool_name == permission_key &&
            !keyed_qualified(attribution.plugin_name + "." + attribution.tool_name)) {
            return attribution.plugin_name;
        }
    }
    const auto* ns = ReservedNamespaceOfUnlocked(permission_key);
    return ns != nullptr ? ns->owner : std::string();
}

std::string ToolRegistry::SiblingKey(std::string_view permission_key,
                                     std::string_view sibling) const {
    const std::string plugin = PluginOf(permission_key);
    if (plugin.empty()) return std::string(sibling);
    // Qualified exactly when name resolution keyed it so (PluginOf's test):
    // two plugins sharing the name is not enough, since aliasing may have
    // left this plugin's copy the bare one.
    const std::string qualified = plugin + "." + std::string(sibling);
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const bool keyed_qualified =
        std::any_of(permission_keys_.begin(), permission_keys_.end(),
                    [&](const auto& entry) { return entry.second == qualified; });
    return keyed_qualified ? qualified : std::string(sibling);
}

const ToolRegistry::ReservedNamespace* ToolRegistry::ReservedNamespaceOfUnlocked(
    std::string_view name) const {
    for (const auto& ns : namespaces_) {
        if (name.rfind(ns.prefix, 0) == 0) return &ns;
    }
    return nullptr;
}

void ToolRegistry::SetPermissionKeys(std::unordered_map<std::string, std::string> keys) {
    const std::lock_guard<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()
    permission_keys_ = std::move(keys);
}

std::string_view ToolRegistry::PermissionKeyFor(std::string_view surface_name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return PermissionKeyForUnlocked(surface_name);
}

std::optional<std::string> ToolRegistry::GroupOf(std::string_view name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = group_owners_.find(std::string(name));
    if (it == group_owners_.end()) return std::nullopt;
    return it->second;
}

std::string ToolRegistry::OriginalNameFor(std::string_view surface_name) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = original_names_.find(std::string(surface_name));
    return it == original_names_.end() ? std::string(surface_name) : it->second;
}

std::vector<ToolRegistry::DeclaredName> ToolRegistry::DeclaredNamesUnlocked() const {
    std::vector<DeclaredName> out;
    out.reserve(attributions_.size());
    for (std::size_t i = 0; i < attributions_.size(); ++i) {
        const auto& attr = attributions_[i];
        const Tool* owner = owners_[i];
        if (const auto alias = alias_surfaces_.find(owner); alias != alias_surfaces_.end()) {
            out.push_back({attr.plugin_name, attr.tool_name, alias->second});
        } else if (const auto it = tools_.find(attr.tool_name);
                   it != tools_.end() && it->second.get() == owner) {
            out.push_back({attr.plugin_name, attr.tool_name, attr.tool_name});
        }
        // Otherwise shadowed: a fatal collision upstream, never served.
    }
    return out;
}

namespace {

struct ReferenceTarget {
    std::string surface;                 // empty: unresolved
    std::vector<std::string> claimants;  // unresolved, several declare it
};

template <typename Names>
ReferenceTarget ResolveReference(const Names& names,
                                 const std::optional<std::string>& declaring_plugin,
                                 std::string_view plugin, std::string_view name) {
    ReferenceTarget target;
    if (!plugin.empty()) {
        for (const auto& declared : names) {
            if (declared.plugin == plugin && declared.name == name) {
                target.surface = declared.surface;
                break;
            }
        }
        return target;
    }
    // The declaring tool's own plugin first: a plugin naming its own sibling
    // means that sibling, whatever else declares the name.
    if (declaring_plugin) {
        for (const auto& declared : names) {
            if (declared.plugin == *declaring_plugin && declared.name == name) {
                target.surface = declared.surface;
                return target;
            }
        }
    }
    std::vector<const typename Names::value_type*> matches;
    for (const auto& declared : names) {
        if (declared.name == name) matches.push_back(&declared);
    }
    if (matches.size() == 1) {
        target.surface = matches.front()->surface;
    } else if (matches.size() > 1) {
        // Two plugins declare it and an alias let both live: which one the
        // author meant depends on who wrote the text, which only a qualified
        // reference says.
        for (const auto* declared : matches) target.claimants.push_back(declared->plugin);
    }
    return target;
}

template <typename Names>
std::optional<std::string> PluginOfSurface(const Names& names, std::string_view surface) {
    for (const auto& declared : names) {
        if (declared.surface == surface) return declared.plugin;
    }
    return std::nullopt;  // a group tool, or no tool at all
}

// `text` with every reference rendered: the surface name of the tool it names,
// else the plain declared name.
template <typename Names>
std::string RenderReferences(std::string_view text, const Names& names,
                             const std::optional<std::string>& declaring_plugin) {
    if (text.find(kToolReferenceOpen) == std::string_view::npos) return std::string(text);
    return RewriteToolReferences(text, [&](std::string_view plugin, std::string_view name) {
        auto target = ResolveReference(names, declaring_plugin, plugin, name);
        return target.surface.empty() ? std::string(name) : std::move(target.surface);
    });
}

// The descriptions a definition carries: its own, and each "description"
// string at any depth of its input_schema (a property's, a nested item's).
void RewriteSchemaDescriptions(nlohmann::json& node,
                               const std::function<std::string(std::string_view)>& rewrite) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            if (it.key() == "description" && it->is_string()) {
                *it = rewrite(it->get_ref<const std::string&>());
            } else {
                RewriteSchemaDescriptions(*it, rewrite);
            }
        }
    } else if (node.is_array()) {
        for (auto& element : node) RewriteSchemaDescriptions(element, rewrite);
    }
}

void RewriteDefinition(llm::ToolDefinition& definition,
                       const std::function<std::string(std::string_view)>& rewrite) {
    definition.description = rewrite(definition.description);
    RewriteSchemaDescriptions(definition.input_schema, rewrite);
}

}  // namespace

std::string ToolRegistry::ResolveToolReferences(std::string_view text,
                                                std::string_view declaring_surface) const {
    if (text.find(kToolReferenceOpen) == std::string_view::npos) return std::string(text);
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto names = DeclaredNamesUnlocked();
    return RenderReferences(text, names, PluginOfSurface(names, declaring_surface));
}

void ToolRegistry::ResolveToolReferences(std::vector<llm::ToolDefinition>& definitions) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto names = DeclaredNamesUnlocked();
    for (auto& definition : definitions) {
        const auto declaring_plugin = PluginOfSurface(names, definition.name);
        RewriteDefinition(definition, [&](std::string_view text) {
            return RenderReferences(text, names, declaring_plugin);
        });
    }
}

std::vector<ToolRegistry::UnresolvedToolReference> ToolRegistry::UnresolvedToolReferences() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto names = DeclaredNamesUnlocked();
    std::vector<UnresolvedToolReference> out;
    std::set<std::pair<std::string, std::string>> seen;  // {tool, reference}
    for (const auto& declared : names) {
        const auto it = tools_.find(declared.surface);
        if (it == tools_.end()) continue;
        llm::ToolDefinition definition = it->second->spec().definition;
        RewriteDefinition(definition, [&](std::string_view text) {
            return RewriteToolReferences(text, [&](std::string_view plugin, std::string_view name) {
                const auto target = ResolveReference(
                    names, std::optional<std::string>(declared.plugin), plugin, name);
                if (target.surface.empty()) {
                    std::string written = std::string(kToolReferenceOpen) +
                                          (plugin.empty() ? "" : std::string(plugin) + ".") +
                                          std::string(name) + "}";
                    if (seen.emplace(declared.surface, written).second) {
                        out.push_back({declared.surface, std::move(written), target.claimants});
                    }
                }
                return std::string(name);
            });
        });
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return std::tie(a.tool, a.reference) < std::tie(b.tool, b.reference);
    });
    return out;
}

void ToolRegistry::ReplaceGroupTools(const std::string& group,
                                     std::vector<std::unique_ptr<Tool>> tools) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_acq_rel);  // see generation()
    // A group lives inside a reserved namespace, or it is not a group: an
    // unreserved prefix would let its names collide with Register()ed tools.
    if (group.empty() || ReservedNamespaceOfUnlocked(group) == nullptr) {
        common::DefaultLogger().warn(
            "tool group '{}' refused -- it is not inside a reserved tool namespace", group);
        return;
    }

    // Retire the group's previous set: out of the map. Matching is on the
    // RECORDING group, not the string prefix: prefix-matching "mcp__a__"
    // would also erase every tool of group "mcp__a_" ("mcp__a___x") -- a
    // restart of "a" wiping a superset namespace. The owner map is the only
    // source of truth that survives ambiguous names. An executor already
    // holding the shared_ptr from Find() keeps the object alive for as long
    // as its invocation runs (bounded by the permission Ask plus the call
    // itself); when the last reference drops, the object destroys itself. No
    // retired list, no process-lifetime accounting.
    for (auto it = tools_.begin(); it != tools_.end();) {
        const auto owner = group_owners_.find(it->first);
        if (owner != group_owners_.end() && owner->second == group) {
            group_owners_.erase(owner);
            it = tools_.erase(it);
        } else {
            ++it;
        }
    }

    // First registration of a name wins within the batch, matching Register().
    // Refusals and duplicates were never Find-able, so no executor can hold
    // them: they destroy right here rather than parking anywhere.
    for (auto& tool : tools) {
        if (!tool) continue;
        const std::string name = tool->spec().name;
        if (name.rfind(group, 0) != 0 || name.size() == group.size()) {
            continue;  // outside this group's prefix: refused, destroyed with the batch
        }
        std::shared_ptr<Tool> shared = std::move(tool);
        if (tools_.count(name)) {
            continue;  // duplicate within the batch (or another group's name): first wins
        }
        tools_.emplace(name, std::move(shared));
        group_owners_.emplace(name, group);
    }
}

}  // namespace minimal::tools

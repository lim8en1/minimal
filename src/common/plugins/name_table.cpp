#include "minimal/plugins/name_table.hpp"

#include <algorithm>
#include <set>

#include "minimal/common/logger.hpp"

namespace minimal::plugins {

std::string StableIdentity(std::string_view plugin_name, std::string_view original_name) {
    std::string identity;
    identity.reserve(plugin_name.size() + 1 + original_name.size());
    identity.append(plugin_name).append(".").append(original_name);
    return identity;
}

void NameTable::Register(std::string plugin_name, std::string original_name) {
    if (plugin_name.find('.') != std::string::npos) {
        common::DefaultLogger().warn(
            "plugin name '{}' contains a dot, which is the qualified-key separator -- "
            "alias and collision identity for its names is ambiguous", plugin_name);
    }
    std::string identity = StableIdentity(plugin_name, original_name);
    identities_.insert(identity);
    if (plugin_name.empty()) core_identities_.insert(identity);
    registrations_.push_back({std::move(plugin_name), std::move(original_name), std::move(identity)});
}

bool NameTable::Claims(std::string_view qualified_key) const {
    return identities_.count(std::string(qualified_key)) != 0;
}

std::vector<std::string> NameTable::PluginsClaiming(std::string_view qualified_key) const {
    std::vector<std::string> plugins;
    if (!Claims(qualified_key)) return plugins;
    for (const auto& r : registrations_) {
        if (r.stable_identity == qualified_key &&
            std::find(plugins.begin(), plugins.end(), r.plugin_name) == plugins.end()) {
            plugins.push_back(r.plugin_name);
        }
    }
    return plugins;
}

bool NameTable::ClaimedByCore(std::string_view qualified_key) const {
    return core_identities_.count(std::string(qualified_key)) != 0;
}

void NameTable::SetAlias(std::string qualified_key, std::string alias) {
    if (policy_ == Policy::kSlot) {
        common::DefaultLogger().warn("alias '{}' targets a non-aliasable key; ignored",
                                     qualified_key);
        return;
    }
    aliases_[std::move(qualified_key)] = std::move(alias);
}

NameTable::Result NameTable::Resolve() const {
    Result result;
    result.entries.reserve(registrations_.size());

    // surface -> claimants, in first-registration order. std::map keeps the
    // collision report sorted by surface.
    std::map<std::string, std::vector<std::string>> claimants;
    // identity -> the first (plugin, name) composing it. Only a DIFFERENT
    // pair makes it ambiguous: one plugin registering a name twice is a
    // collision (below), not a dotted-name problem.
    std::unordered_map<std::string, const Registration*> composed_by;
    std::set<std::string> ambiguous;
    for (const auto& r : registrations_) {
        Entry entry{r.plugin_name, r.original_name, r.stable_identity, r.original_name, false};
        if (const auto it = aliases_.find(r.stable_identity); it != aliases_.end()) {
            entry.surface_name = it->second;
            entry.aliased = true;
        }
        auto& owners = claimants[entry.surface_name];
        owners.push_back(r.plugin_name);
        if (const auto [it, fresh] = composed_by.emplace(r.stable_identity, &r);
            !fresh && (it->second->plugin_name != r.plugin_name ||
                       it->second->original_name != r.original_name)) {
            ambiguous.insert(r.stable_identity);
        }
        result.entries.push_back(std::move(entry));
    }

    for (auto& [surface, owners] : claimants) {
        if (owners.size() < 2) continue;
        std::vector<std::string> unique;
        for (auto& owner : owners) {
            if (std::find(unique.begin(), unique.end(), owner) == unique.end()) {
                unique.push_back(std::move(owner));
            }
        }
        result.collisions.push_back({surface, std::move(unique)});
    }
    result.ambiguous_identities.assign(ambiguous.begin(), ambiguous.end());
    for (const auto& [key, alias] : aliases_) {
        if (identities_.count(key) == 0) result.dangling_aliases.push_back(key);
    }
    std::sort(result.dangling_aliases.begin(), result.dangling_aliases.end());
    return result;
}

AliasRouting RouteAliases(const std::map<std::string, std::string>& aliases,
                          std::span<NameTable* const> tables) {
    AliasRouting routing;
    for (const auto& [key, alias] : aliases) {
        // An empty key names nothing at all: dangling, not core's.
        if (key.empty()) {
            routing.dangling.push_back(key);
            continue;
        }
        // Core's only when core registered it -- by its empty plugin name,
        // not the key's leading dot, which a plugin named ".foo" shares. An
        // unclaimed ".name" is as dangling as any other key.
        const bool core = std::any_of(tables.begin(), tables.end(),
                                      [&](NameTable* table) { return table->ClaimedByCore(key); });
        std::vector<std::string> plugins;
        for (NameTable* table : tables) {
            for (auto& plugin : table->PluginsClaiming(key)) {
                if (plugin.empty()) continue;  // core's own, counted above
                if (std::find(plugins.begin(), plugins.end(), plugin) == plugins.end()) {
                    plugins.push_back(std::move(plugin));
                }
            }
        }
        // Core and a plugin (a dotted name composing core's key) both: as
        // ambiguous as two plugins -- reported as core's, the hosts would
        // still rename the plugin's entry.
        if (plugins.size() > 1 || (core && !plugins.empty())) {
            routing.ambiguous.push_back(key);
            continue;
        }
        if (core) {
            routing.targets_core.push_back(key);
            continue;
        }
        bool named = false;
        bool slotted = false;
        for (NameTable* table : tables) {
            if (!table->Claims(key)) continue;
            if (table->policy() == NameTable::Policy::kName) {
                table->SetAlias(key, alias);
                named = true;
            } else {
                slotted = true;
            }
        }
        if (named) continue;
        (slotted ? routing.targets_slot : routing.dangling).push_back(key);
    }
    return routing;  // std::map iteration: already sorted
}

}  // namespace minimal::plugins

#include "minimal/commands/command_registry.hpp"

#include <algorithm>
#include <set>
#include <unordered_map>
#include <utility>

#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::commands {

void CommandRegistry::Register(std::unique_ptr<Command> command) {
    if (!command) return;
    const std::string original(command->Name());

    // Enforced at the door, because nothing at the dispatch site can: a
    // beside-turn command runs on the bounded RPC pool beside live turns, while
    // RequiresConfirmation blocks on a round-trip to a human. The combination
    // deadlocks one pool slot per invocation (and the pool is bounded), so the
    // registration is refused rather than tolerated.
    if (command->RunsBesideTurn() && command->RequiresConfirmation()) {
        common::DefaultLogger().warn(
            "command '{}' runs beside a turn AND requires confirmation; refused -- a "
            "confirming beside-turn command would deadlock the bounded command pool",
            original);
        return;
    }

    // The alias is keyed by stable identity -- "plugin.original_name" -- which is
    // why it can be written before anyone knows whether a collision exists.
    std::string surface = original;
    if (!attribution_.empty()) {
        const auto it = aliases_.find(attribution_ + "." + original);
        if (it != aliases_.end()) surface = it->second;
    }

    // Recorded even when the surface name is a duplicate: the collision check
    // needs BOTH sides to name them, and a registry that dropped the loser would
    // leave it with only one.
    attributions_.push_back(Attribution{attribution_, original, surface});
    // First registration owns the slot, matching ToolRegistry -- insert_or_assign
    // here made the two registries disagree about who held the slot while the
    // fatal check was pending, for no reason: which object wins is moot when the
    // collision is fatal, so the registries should not disagree at all.
    commands_.emplace(std::move(surface), std::move(command));
}

Command* CommandRegistry::Find(std::string_view name) const {
    const auto it = commands_.find(std::string(name));
    return it == commands_.end() ? nullptr : it->second.get();
}

std::vector<CommandRegistry::Entry> CommandRegistry::All() const {
    std::vector<Entry> out;
    out.reserve(commands_.size());
    for (const auto& [name, command] : commands_) out.push_back(Entry{name, command.get()});
    // Unordered_map iteration order is unspecified, so /help would otherwise
    // list differently run to run. Sorted by SURFACE name, not Name(): the
    // surface key is what the user can actually type.
    std::sort(out.begin(), out.end(),
              [](const Entry& a, const Entry& b) { return a.surface < b.surface; });
    return out;
}

void CommandRegistry::RemoveByAttribution(std::string plugin_name) {
    // First-wins (Register: "first registration owns the slot"), so the
    // WINNER of a surface name is whichever attribution for it appears FIRST
    // in registration order -- computed here, from the full list, before any
    // entries are removed. A losing attribution for the same surface is kept
    // only for collision diagnostics and must never affect whether the
    // winner's slot gets erased: checking "does ANY surviving attribution
    // still name this surface" (the previous approach) let a leftover
    // loser's record block erasure of a winning plugin's command during that
    // winning plugin's own rollback, and conversely erasing on a LOSER's own
    // removal would wrongly drop a slot the loser never owned.
    std::unordered_map<std::string, std::string> winner_plugin;  // surface -> plugin_name
    for (const auto& attr : attributions_) {
        winner_plugin.try_emplace(attr.surface_name, attr.plugin_name);
    }

    std::vector<Attribution> kept;
    kept.reserve(attributions_.size());
    std::vector<std::string> surfaces_owned_by_removed;
    for (auto& attr : attributions_) {
        if (attr.plugin_name == plugin_name) {
            if (winner_plugin[attr.surface_name] == plugin_name) {
                surfaces_owned_by_removed.push_back(attr.surface_name);
            }
        } else {
            kept.push_back(std::move(attr));
        }
    }
    attributions_ = std::move(kept);
    for (const auto& surface : surfaces_owned_by_removed) {
        commands_.erase(surface);
    }
    // Closed, not destroyed: the plugin may still hold its set.
    for (const auto& set : replaceable_) {
        if (set->plugin() == plugin_name) set->Close();
    }
}

ReplaceableCommands& CommandRegistry::OpenReplaceable(std::string plugin) {
    // Not make_shared: the constructor is private to this friend.
    replaceable_.push_back(
        std::shared_ptr<ReplaceableCommands>(new ReplaceableCommands(*this, std::move(plugin))));
    return *replaceable_.back();
}

ReplaceableSnapshot CommandRegistry::Snapshot() const {
    ReplaceableSnapshot out;
    out.reserve(replaceable_.size());
    for (const auto& set : replaceable_) out.push_back(set->Current());
    return out;
}

void CommandRegistry::Erase(const std::string& surface) {
    commands_.erase(surface);
    std::erase_if(attributions_,
                  [&](const Attribution& attr) { return attr.surface_name == surface; });
}

namespace {

// `name` in the first set of `replaceable` holding it; null when none does.
Command* FindReplaceable(const ReplaceableSnapshot& replaceable, const std::string& name) {
    for (const auto& set : replaceable) {
        if (Command* found = set->Find(name)) return found;
    }
    return nullptr;
}

}  // namespace

ReplaceableCommands::ReplaceableCommands(const CommandRegistry& owner, std::string plugin)
    : owner_(owner),
      plugin_(std::move(plugin)),
      current_(std::make_shared<const CommandRegistry>()) {}

ReplaceableCommands::Change ReplaceableCommands::Replace(
    std::vector<std::unique_ptr<Command>> commands) {
    std::lock_guard<std::mutex> replacing(owner_.replace_mu_);
    Change change;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return change;
    }
    // Built outside mu_: a lookup meanwhile reads the set as it was.
    auto next = std::make_shared<CommandRegistry>();
    next->SetAliases(owner_.aliases_);
    next->SetAttribution(plugin_);
    for (auto& command : commands) next->Register(std::move(command));
    next->ClearAttribution();

    // What the code holds wins, then the sets opened before this one. The
    // owner's own map and its set list are fixed once sessions run.
    for (const auto& entry : next->All()) {
        const std::string* holder = nullptr;
        if (owner_.Find(entry.surface) != nullptr) {
            static const std::string kUnknown;
            holder = &kUnknown;
            for (const auto& attr : owner_.attributions_) {
                if (attr.surface_name == entry.surface) {
                    holder = &attr.plugin_name;
                    break;
                }
            }
        } else {
            for (const auto& set : owner_.replaceable_) {
                if (set.get() == this) break;
                if (set->Current()->Find(entry.surface) != nullptr) {
                    holder = &set->plugin();
                    break;
                }
            }
        }
        if (holder != nullptr) change.conflicts.push_back({entry.surface, *holder});
    }
    for (const auto& conflict : change.conflicts) next->Erase(conflict.surface);

    // Declared before the lock, so released after it: the old set's last
    // holder may be a command still running, which keeps it past this swap.
    std::shared_ptr<const CommandRegistry> previous;
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return {};
    previous = std::exchange(current_, next);
    conflicts_ = change.conflicts;
    for (const auto& entry : next->All()) {
        if (previous->Find(entry.surface) == nullptr) change.added.push_back(entry.surface);
    }
    for (const auto& entry : previous->All()) {
        if (next->Find(entry.surface) == nullptr) change.removed.push_back(entry.surface);
    }
    return change;
}

std::shared_ptr<const CommandRegistry> ReplaceableCommands::Current() const {
    std::lock_guard<std::mutex> lock(mu_);
    return current_;
}

std::vector<ReplaceableCommands::Conflict> ReplaceableCommands::conflicts() const {
    std::lock_guard<std::mutex> lock(mu_);
    return conflicts_;
}

void ReplaceableCommands::Close() {
    std::shared_ptr<const CommandRegistry> previous;
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
    conflicts_.clear();
    previous = std::exchange(current_, std::make_shared<const CommandRegistry>());
}

bool ProjectMayShadow(const Command* global_command) {
    return global_command == nullptr ||
           dynamic_cast<const PromptShorthandCommand*>(global_command) != nullptr;
}

Command* FindEffective(const CommandRegistry& global, const ReplaceableSnapshot& replaceable,
                       const CommandRegistry* project, const std::string& name) {
    Command* global_command = global.Find(name);
    if (global_command == nullptr) global_command = FindReplaceable(replaceable, name);
    if (project != nullptr && ProjectMayShadow(global_command)) {
        if (Command* found = project->Find(name)) return found;
    }
    return global_command;
}

std::vector<CommandRegistry::Entry> EffectiveCatalog(const CommandRegistry& global,
                                                     const ReplaceableSnapshot& replaceable,
                                                     const CommandRegistry* project) {
    std::vector<CommandRegistry::Entry> out;
    // Each surface once, the one FindEffective resolves: the project's where
    // it may shadow, else the code's, else the first set's.
    std::set<std::string> taken;
    if (project != nullptr) {
        for (const auto& entry : project->All()) {
            Command* global_command = global.Find(entry.surface);
            if (global_command == nullptr) {
                global_command = FindReplaceable(replaceable, entry.surface);
            }
            if (!ProjectMayShadow(global_command)) continue;
            taken.insert(entry.surface);
            out.push_back(entry);
        }
    }
    for (const auto& entry : global.All()) {
        if (taken.insert(entry.surface).second) out.push_back(entry);
    }
    for (const auto& set : replaceable) {
        for (const auto& entry : set->All()) {
            if (taken.insert(entry.surface).second) out.push_back(entry);
        }
    }
    std::sort(out.begin(), out.end(),
              [](const CommandRegistry::Entry& a, const CommandRegistry::Entry& b) {
                  return a.surface < b.surface;
              });
    return out;
}

}  // namespace minimal::commands

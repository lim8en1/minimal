#pragma once

// A /-command set one plugin replaces whole while the server runs. An SDK
// header: minimal_plugin_register_replaceable_commands hands a plugin its
// set, and the plugin fills it then and whenever what it loads from changed
// (commands-md: its global commands/ directory, rescanned at session start
// and /reload).
//
// Lookup order (FindEffective, EffectiveCatalog): the CommandRegistry's own
// commands -- code, registered once at startup -- first, then the
// replaceable sets in the order they were opened; a project command may
// still shadow a prompt shorthand from either (ProjectMayShadow). A name the
// code already has, or an earlier set holds, is left out of this set and
// reported as a conflict: the other command runs.
//
// A set is a shared, immutable CommandRegistry swapped under a lock, so a
// lookup copies a pointer and never waits on a rescan, and a command found
// in the old set keeps that set alive while it runs (hold the snapshot:
// CommandRegistry::Snapshot).

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/commands/command.hpp"

namespace minimal::commands {

class CommandRegistry;

class ReplaceableCommands {
public:
    // A name this set asked for that another holds.
    struct Conflict {
        std::string surface;  // the name, after plugins.json aliases
        std::string holder;   // who keeps it: "" core, else the plugin's name
    };
    // What a Replace changed, by surface name, sorted.
    struct Change {
        std::vector<std::string> added;
        std::vector<std::string> removed;
        std::vector<Conflict> conflicts;
    };

    // Opened by CommandRegistry::OpenReplaceable for `plugin`, never directly.
    ReplaceableCommands(const CommandRegistry& owner, std::string plugin);

    ReplaceableCommands(const ReplaceableCommands&) = delete;
    ReplaceableCommands& operator=(const ReplaceableCommands&) = delete;

    // Makes `commands` the whole set: a fresh registry built outside the
    // lock, with plugins.json's aliases for this plugin applied, then swapped
    // in. A conflicting name is left out (Change::conflicts), as are the
    // registrations CommandRegistry::Register refuses; two commands of one
    // name keep the first. Any thread; replaces are serialized. After the
    // registry closed the set (its plugin's registration was rolled back),
    // a no-op.
    Change Replace(std::vector<std::unique_ptr<Command>> commands);

    // The set now; never null. Hold it while a command found in it runs.
    std::shared_ptr<const CommandRegistry> Current() const;

    // The conflicts the last Replace reported: what the startup check warns
    // about.
    std::vector<Conflict> conflicts() const;

    const std::string& plugin() const { return plugin_; }

private:
    friend class CommandRegistry;
    // Empties the set for good (CommandRegistry::RemoveByAttribution).
    void Close();

    const CommandRegistry& owner_;
    const std::string plugin_;
    std::mutex replace_mu_;  // one Replace at a time: its diff reads the set it swaps
    mutable std::mutex mu_;  // guards current_, conflicts_ and closed_
    std::shared_ptr<const CommandRegistry> current_;
    std::vector<Conflict> conflicts_;
    bool closed_ = false;
};

}  // namespace minimal::commands

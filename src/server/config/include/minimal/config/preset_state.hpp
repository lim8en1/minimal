#pragma once

// A plugin's prepared per-preset state: what it made of its own `plugins:`
// entry when the preset resolved (agent::PresetStateBinder,
// preset_extensions.hpp). Its options are parsed there once, so a bad value
// fails that preset's resolve instead of every call that reads it, and what
// the plugin's code reads afterwards is this object -- never the raw options.
//
// Opaque and immutable: only the plugin that bound a state knows its type,
// and reads it back by a static_cast in its own code. Core hands each
// plugin's code its own (ToolContext::preset_state,
// PresetToolContext::preset_state, ContextRequest::preset_state,
// TurnGateRequest::preset_state). Another plugin reaches it only through the
// binder's contract header, handing it the whole PresetStates: the contract's
// implementation picks out its own (minimal/ext/skills/learned_visibility.hpp,
// minimal/ext/node/contracts.hpp). A plugin never casts another's state.
//
// In the config layer, beside preset_plugins.hpp, because the tools layer
// carries it too (ToolContext).

#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace minimal::config {

// One plugin's state for one preset. Shared: a preset and every session's
// copy of it hold the one object. Null: the plugin bound none.
using PresetState = std::shared_ptr<const void>;

// Every plugin's state for one preset, by plugin name.
using PresetStates = std::map<std::string, PresetState, std::less<>>;

// The state `plugin` bound for the preset, or null.
inline const void* PresetStateOf(const PresetStates& states, std::string_view plugin) {
    const auto it = states.find(plugin);
    return it == states.end() ? nullptr : it->second.get();
}

}  // namespace minimal::config

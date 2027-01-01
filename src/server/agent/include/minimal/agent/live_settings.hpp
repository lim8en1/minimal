#pragma once

// settings.json's live fields (ApplyPolicy::kLive), taken from a /config
// save without a restart: the default agent and model every new session
// starts with, the models a turn may fall back to, and the settings-level
// compaction strategy -- new sessions at
// once, a running one at its /reload.

#include <string>

#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/session_registry.hpp"

namespace minimal::agent {

// True when the server now runs with `file`'s live fields. False with
// `error` when the file does not parse, or changes the compaction strategy
// to one `strategies` does not hold; then nothing is taken (the file stays
// saved, and a restart warns and falls back to the built-in). Any thread.
bool ApplyLiveSettings(const nlohmann::json& file, AgentPresetRegistry& presets,
                       SessionRegistry& sessions, const CompactionStrategyRegistry& strategies,
                       std::string& error);

}  // namespace minimal::agent

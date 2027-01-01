#include "minimal/agent/live_settings.hpp"

#include <exception>

#include "minimal/config/settings_config.hpp"

namespace minimal::agent {

bool ApplyLiveSettings(const nlohmann::json& file, AgentPresetRegistry& presets,
                       SessionRegistry& sessions, const CompactionStrategyRegistry& strategies,
                       std::string& error) {
    config::SettingsConfig settings;
    try {
        settings = config::ParseSettingsConfig(file);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    // Checked before anything is taken: a refused save changes nothing. Only
    // a name being changed: one the server already runs with unregistered
    // (the seeded "structured" with its plugin disabled; startup warned) must
    // not hold back the other live fields.
    const std::string& strategy = settings.compaction.compaction_strategy;
    if (strategy != sessions.compaction_strategy() && strategies.Find(strategy) == nullptr) {
        error = UnregisteredStrategyError(strategies, strategy);
        return false;
    }
    presets.SetDefaults(settings.default_agent_preset, settings.default_model);
    presets.SetFallbackModels(settings.fallback_models);
    sessions.SetCompactionStrategy(strategy);
    return true;
}

}  // namespace minimal::agent

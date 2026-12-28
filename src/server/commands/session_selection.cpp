#include "minimal/commands/session_selection.hpp"

#include <exception>
#include <utility>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/config/providers_config.hpp"

namespace minimal::commands {

CommandResult SelectAgentPreset(SessionControl& session, const agent::PresetCatalog& presets,
                                const std::string& name) {
    if (name.empty()) return CommandResult::Error("no agent preset named");
    agent::AgentPreset resolved;
    try {
        // The session's root anchors project-local discovery: a project preset
        // resolves exactly as the session's own creation did.
        const auto& chosen = session.model_override();
        resolved = presets.Resolve(
            name, session.project_root(), /*for_child=*/false,
            chosen ? chosen : std::optional<common::ModelRef>(session.preset().model_ref));
    } catch (const std::exception& error) {
        return CommandResult::Error(error.what());
    }
    const std::string key = resolved.key;
    session.ApplyPreset(std::move(resolved));
    // ApplyPreset keeps the previous preset when it cannot reach the new one's
    // provider (logged there): a switch that did not happen is not a success.
    if (session.preset().key != key) {
        return CommandResult::Error("agent preset '" + name +
                                    "' could not be applied; the session keeps '" +
                                    session.preset().key + "'");
    }
    // The full reference, not the bare model id: two references can name the
    // same model at the same url with different limits.
    return CommandResult::Ok("agent: " + name + " (model " + session.preset().model_ref.str() +
                             ")");
}

CommandResult SelectModel(SessionControl& session, const agent::PresetCatalog& presets,
                          const std::optional<common::ModelRef>& ref) {
    const std::optional<common::ModelRef> target = ref ? ref : presets.DefaultModel();
    if (!target) {
        return CommandResult::Error(
            "there is no default model (settings.json default_model is unset or does not "
            "resolve, and several models are configured)");
    }
    const auto model = presets.providers().Resolve(*target);
    if (model == nullptr) {
        return CommandResult::Error(ref ? "unknown model '" + target->str() + "'"
                                        : "the default model '" + target->str() +
                                              "' does not resolve");
    }
    auto preset = session.preset();
    agent::ApplyModel(preset, *model);
    const std::string applied = preset.model_ref.str();
    session.ApplyPreset(std::move(preset));
    if (session.preset().model_ref.str() != applied) {
        return CommandResult::Error("model '" + target->str() +
                                    "' could not be applied; the session keeps '" +
                                    session.preset().model_ref.str() + "'");
    }
    // Recorded on the SESSION, not folded into the preset, so a later agent
    // switch re-applies it rather than resolving it away. After the apply:
    // a switch that did not happen records nothing.
    session.set_model_override(ref);
    return CommandResult::Ok(ref ? "model: " + target->str()
                                 : "model: default (" + target->str() + ")");
}

}  // namespace minimal::commands

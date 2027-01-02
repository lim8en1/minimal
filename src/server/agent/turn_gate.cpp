#include "minimal/agent/turn_gate.hpp"

#include "minimal/agent/agent_preset.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace minimal::agent {

TurnGateRegistry::TurnGateRegistry(common::Logger& logger) : logger_(logger) {}

void TurnGateRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void TurnGateRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

void TurnGateRegistry::Register(std::shared_ptr<TurnGate> gate) {
    if (gate == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back({attribution_.empty() ? "core" : attribution_, std::move(gate)});
}

void TurnGateRegistry::RemoveByAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.plugin == plugin_name; });
}

std::size_t TurnGateRegistry::CountOwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        entries_.begin(), entries_.end(),
        [&](const Entry& entry) { return entry.plugin == plugin_name; }));
}

TurnGateVerdict TurnGateRegistry::Check(const TurnGateRequest& request) const {
    // Snapshot under the lock, call outside it: a gate is plugin code.
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries = entries_;
    }
    // A gate after one that replaced the prompt is asked about the
    // replacement: it guards what runs, not what was sent.
    std::optional<std::string> replaced;
    for (const auto& entry : entries) {
        TurnGateRequest asked{request.session_id, request.preset,
                              replaced ? *replaced : request.prompt, request.continues_session,
                              config::PresetStateOf(request.preset.plugin_states, entry.plugin)};
        try {
            TurnGateVerdict verdict = entry.gate->Check(asked);
            if (verdict.rejection) return TurnGateVerdict{std::move(verdict.rejection), {}};
            // A continuation runs the task's own text: its input was checked,
            // and made into a prompt, when the task started.
            if (verdict.prompt && !request.continues_session) replaced = std::move(verdict.prompt);
        } catch (const std::exception& error) {
            logger_.warn("session {}: turn gate from '{}' threw; rejecting the turn: {}",
                         request.session_id, entry.plugin, error.what());
            return TurnGateVerdict{"turn gate '" + entry.plugin + "' failed: " + error.what(), {}};
        } catch (...) {
            logger_.warn("session {}: turn gate from '{}' threw; rejecting the turn",
                         request.session_id, entry.plugin);
            return TurnGateVerdict{"turn gate '" + entry.plugin + "' failed", {}};
        }
    }
    return TurnGateVerdict{std::nullopt, std::move(replaced)};
}

}  // namespace minimal::agent

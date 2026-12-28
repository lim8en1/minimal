#include "minimal/agent/round_gate.hpp"

#include "minimal/agent/stop_code.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace minimal::agent {

RoundGateRegistry::RoundGateRegistry(common::Logger& logger) : logger_(logger) {}

void RoundGateRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void RoundGateRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

void RoundGateRegistry::Register(std::shared_ptr<RoundGate> gate) {
    if (gate == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back({attribution_.empty() ? "core" : attribution_, std::move(gate)});
}

void RoundGateRegistry::RemoveByAttribution(const std::string& plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.plugin == plugin_name; });
}

std::size_t RoundGateRegistry::CountOwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        entries_.begin(), entries_.end(),
        [&](const Entry& entry) { return entry.plugin == plugin_name; }));
}

std::optional<RoundGateRegistry::Refusal> RoundGateRegistry::Check(
    const RoundGateRequest& request, const nlohmann::json& run_options) const {
    // Snapshot under the lock, call outside it: a gate is plugin code.
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries = entries_;
    }
    static const nlohmann::json kNone;
    for (const auto& entry : entries) {
        const auto options = run_options.is_object() ? run_options.find(entry.plugin)
                                                     : run_options.end();
        const RoundGateRequest own{request.session_id,
                                   request.launched_by_session_id,
                                   request.root_session_id,
                                   request.depth,
                                   request.model,
                                   request.provider,
                                   request.round,
                                   request.turn,
                                   request.turn_rounds,
                                   request.estimated_input_tokens,
                                   request.max_output_tokens,
                                   options != run_options.end() ? *options : kNone};
        try {
            if (auto refusal = entry.gate->Check(own)) {
                return Refusal{entry.plugin, std::move(refusal->reason),
                               CheckedStopCode(entry.plugin, refusal->code, logger_)};
            }
        } catch (const std::exception& error) {
            logger_.warn("session {}: round gate from '{}' threw; refusing the request: {}",
                         request.session_id, entry.plugin, error.what());
            return Refusal{entry.plugin, std::string("the gate failed: ") + error.what(), {}};
        } catch (...) {
            logger_.warn("session {}: round gate from '{}' threw; refusing the request",
                         request.session_id, entry.plugin);
            return Refusal{entry.plugin, "the gate failed", {}};
        }
    }
    return std::nullopt;
}

}  // namespace minimal::agent

#include "minimal/agent/round_guard.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace minimal::agent {

std::optional<RoundGuardSet::Stop> RoundGuardSet::OnRound(std::span<const RoundCall> calls) {
    for (auto it = guards_.begin(); it != guards_.end();) {
        try {
            if (auto stop = it->guard->OnRound(calls)) return Stop{it->plugin, std::move(*stop)};
            ++it;
        } catch (const std::exception& error) {
            if (logger_ != nullptr) {
                logger_->warn("session {}: round guard from '{}' threw; dropped for this turn: {}",
                              session_id_, it->plugin, error.what());
            }
            it = guards_.erase(it);
        } catch (...) {
            if (logger_ != nullptr) {
                logger_->warn("session {}: round guard from '{}' threw; dropped for this turn",
                              session_id_, it->plugin);
            }
            it = guards_.erase(it);
        }
    }
    return std::nullopt;
}

RoundGuardRegistry::RoundGuardRegistry(common::Logger& logger) : logger_(logger) {}

void RoundGuardRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void RoundGuardRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

void RoundGuardRegistry::Register(std::shared_ptr<RoundGuardFactory> factory) {
    if (factory == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back({attribution_.empty() ? "core" : attribution_, std::move(factory)});
}

void RoundGuardRegistry::RemoveByAttribution(const std::string& plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.plugin == plugin_name; });
}

std::size_t RoundGuardRegistry::CountOwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        entries_.begin(), entries_.end(),
        [&](const Entry& entry) { return entry.plugin == plugin_name; }));
}

RoundGuardSet RoundGuardRegistry::Begin(const RoundGuardTurn& turn) const {
    // Snapshot under the lock, call outside it: a factory is plugin code.
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries = entries_;
    }
    RoundGuardSet set;
    set.session_id_ = turn.session_id;
    set.logger_ = &logger_;
    for (const auto& entry : entries) {
        try {
            if (auto guard = entry.factory->Begin(turn)) {
                set.guards_.push_back({entry.plugin, std::move(guard)});
            }
        } catch (const std::exception& error) {
            logger_.warn("session {}: round guard from '{}' failed to start; skipped: {}",
                         turn.session_id, entry.plugin, error.what());
        } catch (...) {
            logger_.warn("session {}: round guard from '{}' failed to start; skipped",
                         turn.session_id, entry.plugin);
        }
    }
    return set;
}

}  // namespace minimal::agent

#include "minimal/agent/stream_guard.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace minimal::agent {

std::optional<StreamGuardSet::Stop> StreamGuardSet::OnDelta(StreamChannel channel,
                                                            std::string_view delta) {
    for (auto it = guards_.begin(); it != guards_.end();) {
        try {
            if (auto stop = it->guard->OnDelta(channel, delta)) {
                return Stop{it->plugin, channel, std::move(*stop)};
            }
            ++it;
        } catch (const std::exception& error) {
            if (logger_ != nullptr) {
                logger_->warn(
                    "session {}: stream guard from '{}' threw; dropped for this response: {}",
                    session_id_, it->plugin, error.what());
            }
            it = guards_.erase(it);
        } catch (...) {
            if (logger_ != nullptr) {
                logger_->warn("session {}: stream guard from '{}' threw; dropped for this response",
                              session_id_, it->plugin);
            }
            it = guards_.erase(it);
        }
    }
    return std::nullopt;
}

StreamGuardRegistry::StreamGuardRegistry(common::Logger& logger) : logger_(logger) {}

void StreamGuardRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void StreamGuardRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

void StreamGuardRegistry::Register(std::shared_ptr<StreamGuardFactory> factory) {
    if (factory == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back({attribution_.empty() ? "core" : attribution_, std::move(factory)});
}

void StreamGuardRegistry::RemoveByAttribution(const std::string& plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.plugin == plugin_name; });
}

std::size_t StreamGuardRegistry::CountOwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        entries_.begin(), entries_.end(),
        [&](const Entry& entry) { return entry.plugin == plugin_name; }));
}

StreamGuardSet StreamGuardRegistry::Begin(const StreamGuardRequest& request) const {
    // Snapshot under the lock, call outside it: a factory is plugin code.
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries = entries_;
    }
    StreamGuardSet set;
    set.session_id_ = request.session_id;
    set.logger_ = &logger_;
    for (const auto& entry : entries) {
        try {
            if (auto guard = entry.factory->Begin(request)) {
                set.guards_.push_back({entry.plugin, std::move(guard)});
            }
        } catch (const std::exception& error) {
            logger_.warn("session {}: stream guard from '{}' failed to start; skipped: {}",
                         request.session_id, entry.plugin, error.what());
        } catch (...) {
            logger_.warn("session {}: stream guard from '{}' failed to start; skipped",
                         request.session_id, entry.plugin);
        }
    }
    return set;
}

}  // namespace minimal::agent

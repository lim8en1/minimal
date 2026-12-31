#include "minimal/agent/reload_registry.hpp"

#include <exception>
#include <utility>

namespace minimal::agent {

ReloadRegistry::ReloadRegistry(common::Logger& logger) : logger_(logger) {}

void ReloadRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void ReloadRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

void ReloadRegistry::Register(std::string name, ReloadFn reload) {
    if (!reload) return;
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back(
        {attribution_.empty() ? "core" : attribution_, std::move(name), std::move(reload)});
}

void ReloadRegistry::RemoveByAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.plugin == plugin_name; });
}

std::vector<std::string> ReloadRegistry::OwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    for (const auto& entry : entries_) {
        if (entry.plugin == plugin_name) out.push_back(entry.name);
    }
    return out;
}

std::vector<ReloadRegistry::Outcome> ReloadRegistry::ReloadAll(const ReloadScope& scope) const {
    // Snapshot under the lock, call outside it: a refresh is plugin code and
    // reads files.
    std::vector<Entry> entries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries = entries_;
    }
    std::vector<Outcome> out;
    out.reserve(entries.size());
    for (const auto& entry : entries) {
        Outcome outcome{entry.name, {}};
        try {
            outcome.report = entry.reload(scope);
        } catch (const std::exception& error) {
            logger_.warn("reload of {} (from '{}') failed: {}", entry.name, entry.plugin,
                         error.what());
            outcome.report = {};
            outcome.report.problems.push_back(std::string("could not be reloaded: ") +
                                              error.what());
        } catch (...) {
            logger_.warn("reload of {} (from '{}') failed", entry.name, entry.plugin);
            outcome.report = {};
            outcome.report.problems.emplace_back("could not be reloaded");
        }
        out.push_back(std::move(outcome));
    }
    return out;
}

}  // namespace minimal::agent

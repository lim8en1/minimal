#include "minimal/commands/project_command_source.hpp"

#include <algorithm>

#include "minimal/commands/policy.hpp"

namespace minimal::commands {

ProjectCommandSource::Entry& ProjectCommandSource::Touch(
    const std::filesystem::path& project_root) const {
    auto it = cache_.find(project_root);
    if (it == cache_.end()) {
        // A new root past the bound evicts the least recently used one; a
        // registry still held by a running command lives on with its holder.
        if (cache_.size() >= kMaxCachedProjectRoots) {
            cache_.erase(std::min_element(cache_.begin(), cache_.end(),
                                          [](const auto& a, const auto& b) {
                                              return a.second.last_used < b.second.last_used;
                                          }));
        }
        it = cache_.emplace(project_root, Entry{}).first;
    }
    it->second.last_used = ++use_clock_;
    return it->second;
}

std::shared_ptr<const CommandRegistry> ProjectCommandSource::For(
    const std::filesystem::path& project_root) const {
    if (trust_ != nullptr && !trust_->Allows(project_root)) {
        // Recorded, so Cached() answers an untrusted root without asking
        // trust (which can stat the filesystem); a later grant fingerprints
        // differently and rebuilds.
        std::lock_guard<std::mutex> lock(mutex_);
        Entry& entry = Touch(project_root);
        entry.registry = empty_;
        entry.fingerprint = kUntrustedFingerprint;
        return empty_;
    }
    // Outside the lock: stat-level work per plugin, and a lookup for one
    // root must not wait on another root's fingerprint. An empty root has
    // nothing to discover and so nothing to fingerprint.
    const std::string fingerprint =
        project_root.empty() ? std::string{} : loader_.ProjectCommandsFingerprint(project_root);

    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = cache_.find(project_root);
        it != cache_.end() && it->second.fingerprint == fingerprint) {
        it->second.last_used = ++use_clock_;
        return it->second.registry;
    }

    // A miss or a stale entry. Built under mutex_ (a plugin hook cannot take
    // any lock it might want here without deadlocking, same as before): this
    // runs once per distinct root plus once per edit, not per lookup, so
    // serializing it is the cost AgentPresetRegistry's cache pays for a
    // concurrent miss. The replaced registry stays alive for whoever still
    // holds it.
    auto registry = std::make_shared<CommandRegistry>();
    if (!project_root.empty()) {
        loader_.RegisterProjectCommands(*registry, project_root);
    }
    Entry& entry = Touch(project_root);
    entry.registry = std::move(registry);
    entry.fingerprint = fingerprint;
    return entry.registry;
}

std::shared_ptr<const CommandRegistry> ProjectCommandSource::Cached(
    const std::filesystem::path& project_root) const {
    // No trust query here: it can stat the filesystem. For() records an
    // untrusted root's empty registry, and execution resolves through For(),
    // which asks trust afresh, so a stale answer only classifies.
    if (project_root.empty()) return empty_;
    // try_lock: For() builds under this mutex, through plugin hooks.
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return nullptr;
    const auto it = cache_.find(project_root);
    return it != cache_.end() ? it->second.registry : nullptr;
}

}  // namespace minimal::commands

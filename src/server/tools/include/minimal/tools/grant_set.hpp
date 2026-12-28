#pragma once

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace minimal::tools {

// The grants a human minted from prompts ("allow `/usr/bin/make *` for this
// run"), held for ONE UNIT of work: a session that tops its unit and every
// session under it share one set (SessionRegistry::GrantsForUnit), so one
// approval covers the whole run instead of asking again in each child --
// prompting often pushes people to bypass, not to review. In memory only,
// never persisted, never seeded from config (ARCHITECTURE.md "Consent
// scoping"); it ends with the last live session of its unit.
//
// Thread-safe: the sessions of a unit gate their calls on their own workers,
// concurrently. A grant answers only an Ask (a rule's deny, a pattern ask and
// each session's own preset rules still hold), so sharing it widens no rule.
class GrantSet {
public:
    bool Holds(const std::string& key) const {
        std::lock_guard lock(mutex_);
        return keys_.count(key) != 0;
    }
    // Every key held (the conjunction a disclosure needs). Empty holds nothing.
    bool HoldsAll(const std::vector<std::string>& keys) const {
        std::lock_guard lock(mutex_);
        return !keys.empty() && std::all_of(keys.begin(), keys.end(), [this](const auto& key) {
            return keys_.count(key) != 0;
        });
    }
    void Add(const std::string& key) {
        std::lock_guard lock(mutex_);
        keys_.insert(key);
    }
    bool Revoke(const std::string& key) {
        std::lock_guard lock(mutex_);
        return keys_.erase(key) != 0;
    }
    std::size_t RevokeAll() {
        std::lock_guard lock(mutex_);
        const std::size_t count = keys_.size();
        keys_.clear();
        return count;
    }
    // Sorted, for listings and deterministic tests.
    std::vector<std::string> Keys() const {
        std::vector<std::string> keys;
        {
            std::lock_guard lock(mutex_);
            keys.assign(keys_.begin(), keys_.end());
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }
    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return keys_.size();
    }

private:
    mutable std::mutex mutex_;
    std::unordered_set<std::string> keys_;
};

}  // namespace minimal::tools

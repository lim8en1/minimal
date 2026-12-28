#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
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
    // A key new to the set runs every watch, on the adding thread, once the
    // key is held.
    void Add(const std::string& key) {
        {
            std::lock_guard lock(mutex_);
            if (!keys_.insert(key).second) return;
        }
        std::lock_guard lock(watch_mutex_);
        for (const auto& [id, on_add] : watches_) {
            // A watch that fails leaves its ask to its human, the safe way;
            // the grant itself already landed.
            try {
                on_add();
            } catch (...) {
            }
        }
    }

    // A watch on the set while an ask waits in some session of the unit
    // (ToolExecutor::AskHuman): a grant landing elsewhere may cover it.
    // `on_add` runs after each new key, on the adding thread, with the keys
    // readable (Holds, HoldsAll) but the watch lock held: it must not block
    // or call Add, Watch or end a watch -- each session's Add waits for it.
    // Ending the watch waits out an `on_add` running and none runs after, so
    // it may borrow what the watcher holds.
    class Watching {
    public:
        ~Watching() {
            std::lock_guard lock(set_.watch_mutex_);
            set_.watches_.erase(id_);
        }
        Watching(const Watching&) = delete;
        Watching& operator=(const Watching&) = delete;

    private:
        friend class GrantSet;
        Watching(GrantSet& set, std::uint64_t id) : set_(set), id_(id) {}
        GrantSet& set_;
        std::uint64_t id_;
    };
    [[nodiscard]] Watching Watch(std::function<void()> on_add) {
        std::lock_guard lock(watch_mutex_);
        const std::uint64_t id = next_watch_++;
        watches_.emplace(id, std::move(on_add));
        return Watching(*this, id);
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
    // Apart from mutex_, so a watch reads the set, and held while watches
    // run, so ending one waits for it.
    std::mutex watch_mutex_;
    std::map<std::uint64_t, std::function<void()>> watches_;
    std::uint64_t next_watch_ = 0;
};

}  // namespace minimal::tools

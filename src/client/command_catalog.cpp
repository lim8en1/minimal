#include "minimal/client/command_catalog.hpp"

#include <algorithm>
#include <utility>

#include "minimal/client/ui_policy.hpp"

namespace minimal::client {

CommandCatalogCache::CommandCatalogCache(Entries client_side, Fetch fetch,
                                         std::chrono::milliseconds min_refresh,
                                         std::function<Clock::time_point()> now)
    : state_(std::make_shared<State>()),
      fetch_(std::move(fetch)),
      min_refresh_(min_refresh),
      now_(std::move(now)) {
    state_->client_only = std::make_shared<const Entries>(client_side);
    state_->client_side = std::move(client_side);
}

std::string CommandCatalogCache::ScopeKey(const std::string& session_id,
                                          const std::string& project_root) {
    return session_id.empty() ? "r:" + project_root : "s:" + session_id;
}

namespace {
// A server list plus the client's own entries -- the one merge rule, shared by
// Seed and the fetch completion (which cannot use MergeLocked: it holds only a
// weak reference to the state). A client entry replaces a server one of the
// same name: the client intercepts that name before any dispatch
// (CommandRouter), so listing the server's would offer a command the line
// can never reach.
CommandCatalogCache::Snapshot Merge(CommandCatalogCache::Entries server,
                                    const CommandCatalogCache::Entries& client_side) {
    std::erase_if(server, [&](const CommandCatalogEntry& entry) {
        return std::any_of(client_side.begin(), client_side.end(),
                           [&](const CommandCatalogEntry& own) { return own.name == entry.name; });
    });
    server.insert(server.end(), client_side.begin(), client_side.end());
    return std::make_shared<const CommandCatalogCache::Entries>(std::move(server));
}
}  // namespace

CommandCatalogCache::Slot& CommandCatalogCache::TouchLocked(const std::string& key) {
    Slot& slot = state_->slots[key];
    slot.last_read = ++state_->reads;
    if (state_->slots.size() <= kCommandCatalogScopesKept) return slot;
    // Drop the least recently read scope other than this one; an in-flight
    // fetch's completion finds its slot gone and publishes nothing.
    auto oldest = state_->slots.end();
    for (auto it = state_->slots.begin(); it != state_->slots.end(); ++it) {
        if (it->first == key) continue;
        if (oldest == state_->slots.end() || it->second.last_read < oldest->second.last_read) {
            oldest = it;
        }
    }
    if (oldest != state_->slots.end()) state_->slots.erase(oldest);
    return slot;
}

CommandCatalogCache::Snapshot CommandCatalogCache::MergeLocked(Entries server) const {
    return Merge(std::move(server), state_->client_side);
}

void CommandCatalogCache::SetClientSide(Entries client_side) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->client_only = std::make_shared<const Entries>(client_side);
    state_->client_side = std::move(client_side);
    state_->slots.clear();
    state_->seed.reset();
}

void CommandCatalogCache::Seed(const std::string& session_id, const std::string& project_root,
                               Entries server) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    Snapshot merged = MergeLocked(std::move(server));
    Slot& slot = TouchLocked(ScopeKey(session_id, project_root));
    slot.snapshot = merged;
    slot.started = true;
    slot.last_start = now_();
    state_->seed = std::move(merged);
}

CommandCatalogCache::Snapshot CommandCatalogCache::Get(const std::string& session_id,
                                                       const std::string& project_root) {
    const std::string key = ScopeKey(session_id, project_root);
    Snapshot answer;
    bool start = false;
    std::uint64_t fetch = 0;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        Slot& slot = TouchLocked(key);
        const auto now = now_();
        if (fetch_ && !slot.in_flight &&
            (!slot.started || now - slot.last_start >= min_refresh_)) {
            slot.in_flight = true;
            slot.started = true;
            slot.last_start = now;
            slot.fetch = fetch = ++state_->fetches;
            start = true;
        }
        answer = slot.snapshot ? slot.snapshot
                 : state_->seed ? state_->seed
                                : state_->client_only;
    }
    // Outside the lock: a Fetch may complete synchronously.
    if (start) {
        std::weak_ptr<State> weak = state_;
        fetch_(session_id, project_root, [weak, key, fetch](std::optional<Entries> server) {
            const auto state = weak.lock();
            if (!state) return;   // the cache is gone; nothing to publish into
            std::lock_guard<std::mutex> lock(state->mutex);
            const auto found = state->slots.find(key);
            // The scope was dropped meanwhile (and maybe re-created, with a
            // fetch of its own): this one answers for nothing there.
            if (found == state->slots.end() || found->second.fetch != fetch) return;
            Slot& slot = found->second;
            slot.in_flight = false;
            // A failure keeps the last known list; the next Get past
            // min_refresh retries.
            if (!server) return;
            slot.snapshot = Merge(std::move(*server), state->client_side);
        });
    }
    return answer;
}

bool CommandCatalogCache::Listed(const std::string& session_id, const std::string& project_root) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto it = state_->slots.find(ScopeKey(session_id, project_root));
    // The seed is another scope's list (Seed fills its own slot): a project
    // command it lacks may exist here, so it proves nothing for this scope.
    return it != state_->slots.end() && it->second.snapshot != nullptr;
}

}  // namespace minimal::client

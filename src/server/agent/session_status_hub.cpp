#include "minimal/agent/session_status_hub.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <unordered_set>

#include "minimal/common/clock.hpp"

namespace minimal::agent {

// One watch's queue. Everything but `scope` is under the hub's mutex_, and
// `cv` waits on it.
struct SessionStatusHub::Watcher {
    explicit Watcher(StatusScope watched) : scope(std::move(watched)) {}

    const StatusScope scope;
    // The members that changed since the last batch, oldest first, each once.
    std::deque<std::string> queue;
    std::unordered_set<std::string> queued;
    // The members forgotten since the last batch. Counted against the same
    // bound as `queue`.
    std::vector<std::string> removed;
    std::unordered_set<std::string> removed_set;
    // The next batch is a snapshot: the first one, and the one after an
    // overflow (which also sets `resync`). While one is due nothing is
    // queued -- it reads every member when it is taken.
    bool snapshot_due = true;
    bool resync = false;
    std::condition_variable cv;
};

std::shared_ptr<SessionStatusHub> SessionStatusHub::Make(Limits limits) {
    return std::shared_ptr<SessionStatusHub>(new SessionStatusHub(limits));
}

bool SessionStatusHub::InScopeLocked(const StatusScope& scope, const StatusMember& member) const {
    if (scope.kind == StatusScope::Kind::kUnit) {
        return member.session_id == scope.id || member.root_session_id == scope.id;
    }
    // Its own group, or (Joined, Regrouped) its unit top's: what it carries
    // is the answer, so a top the hub has since forgotten takes nothing away.
    return member.group_id == scope.id;
}

void SessionStatusHub::MarkLocked(const StatusMember& member) {
    for (const auto& watcher : watchers_) {
        if (InScopeLocked(watcher->scope, member)) {
            EnqueueLocked(*watcher, member.session_id, /*removed=*/false);
        }
    }
}

void SessionStatusHub::EnqueueLocked(Watcher& watcher, const std::string& session_id,
                                     bool removed) const {
    if (watcher.snapshot_due) return;
    if (removed) {
        if (watcher.removed_set.count(session_id) != 0) return;
        // Forgotten supersedes changed: there is no status left to read.
        if (watcher.queued.erase(session_id) != 0) {
            watcher.queue.erase(std::find(watcher.queue.begin(), watcher.queue.end(), session_id));
        }
    } else if (watcher.queued.count(session_id) != 0) {
        return;
    } else if (watcher.removed_set.erase(session_id) != 0) {
        // Joined again after it was forgotten: it is a member, not a removal.
        watcher.removed.erase(
            std::find(watcher.removed.begin(), watcher.removed.end(), session_id));
    }
    if (watcher.queue.size() + watcher.removed.size() >= limits_.queue) {
        // Fallen behind: drop what it holds rather than grow, and give it the
        // scope afresh. The publisher never waits on a watcher.
        watcher.queue.clear();
        watcher.queued.clear();
        watcher.removed.clear();
        watcher.removed_set.clear();
        watcher.resync = true;
        watcher.snapshot_due = true;
    } else if (removed) {
        watcher.removed.push_back(session_id);
        watcher.removed_set.insert(session_id);
    } else {
        watcher.queue.push_back(session_id);
        watcher.queued.insert(session_id);
    }
    watcher.cv.notify_all();
}

void SessionStatusHub::Joined(StatusMember member) {
    const std::lock_guard<std::mutex> lock(mutex_);
    // A session under a group member is in the group: a child carries its
    // launcher's group from its start, and one started under a top that
    // joined the group later takes the top's here.
    if (member.group_id.empty() && !member.root_session_id.empty()) {
        if (const auto root = members_.find(member.root_session_id); root != members_.end()) {
            member.group_id = root->second.member.group_id;
        }
    }
    Record& record = members_[member.session_id];
    // A resume rejoins with what its row says; a group it held here (its
    // top's, or one UpdateGroup gave it live) stays.
    if (member.group_id.empty()) member.group_id = record.member.group_id;
    if (record.member.ended) --ended_count_;
    record.member = std::move(member);
    record.member.ended.reset();
    MarkLocked(record.member);
}

void SessionStatusHub::Left(const std::string& session_id, SessionLabels labels) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = members_.find(session_id);
    if (it == members_.end()) return;
    if (!it->second.member.ended) ++ended_count_;
    it->second.member.ended = StatusMember::Ended{common::NowMillis(), std::move(labels)};
    it->second.ended_since = std::chrono::steady_clock::now();
    MarkLocked(it->second.member);
    PruneEndedLocked();
}

void SessionStatusHub::Forgotten(const std::vector<std::string>& session_ids) {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& id : session_ids) {
        const auto it = members_.find(id);
        if (it == members_.end()) continue;
        for (const auto& watcher : watchers_) {
            if (InScopeLocked(watcher->scope, it->second.member)) {
                EnqueueLocked(*watcher, id, /*removed=*/true);
            }
        }
        if (it->second.member.ended) --ended_count_;
        members_.erase(it);
    }
}

void SessionStatusHub::Regrouped(const std::vector<std::string>& session_ids,
                                 const std::string& group_id) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::unordered_set<std::string> joining(session_ids.begin(), session_ids.end());
    // The sessions joining, and every session under one of them (a group
    // takes tops, so `joining` names units): the group's watchers gain them
    // all now, not when each next changes.
    for (auto& [id, record] : members_) {
        StatusMember& member = record.member;
        const bool top = joining.count(id) != 0;
        const bool under = !member.root_session_id.empty() &&
                           joining.count(member.root_session_id) != 0 && member.group_id.empty();
        if (!top && !under) continue;
        member.group_id = group_id;
        MarkLocked(member);
    }
}

void SessionStatusHub::Changed(const std::string& session_id) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = members_.find(session_id);
    if (it != members_.end()) MarkLocked(it->second.member);
}

std::function<void()> SessionStatusHub::NotifierFor(const std::string& session_id) {
    return [hub = weak_from_this(), session_id] {
        if (const auto held = hub.lock()) held->Changed(session_id);
    };
}

bool SessionStatusHub::QueuedLocked(const std::string& session_id) const {
    for (const auto& watcher : watchers_) {
        if (watcher->queued.count(session_id) != 0) return true;
    }
    return false;
}

void SessionStatusHub::PruneEndedLocked() {
    if (ended_count_ == 0) return;
    // Never one a watcher has yet to be told ended: its change would be
    // lost. It goes on a later pass (the queues are bounded, so is the
    // overshoot).
    const auto now = std::chrono::steady_clock::now();
    for (auto it = members_.begin(); it != members_.end();) {
        if (it->second.member.ended && now - it->second.ended_since >= limits_.ended_retention &&
            !QueuedLocked(it->first)) {
            it = members_.erase(it);
            --ended_count_;
        } else {
            ++it;
        }
    }
    if (ended_count_ <= limits_.ended) return;
    // Past the count: the longest-ended go first.
    std::vector<std::pair<std::chrono::steady_clock::time_point, std::string>> ended;
    ended.reserve(ended_count_);
    for (const auto& [id, record] : members_) {
        if (record.member.ended && !QueuedLocked(id)) ended.emplace_back(record.ended_since, id);
    }
    std::sort(ended.begin(), ended.end());
    const std::size_t excess = std::min(ended_count_ - limits_.ended, ended.size());
    for (std::size_t i = 0; i < excess; ++i) members_.erase(ended[i].second);
    ended_count_ -= excess;
}

SessionStatusHub::Batch SessionStatusHub::TakeLocked(Watcher& watcher) {
    Batch batch;
    if (!watcher.snapshot_due) {
        for (const auto& id : watcher.queue) {
            // Always found: a queued member is neither pruned (PruneEndedLocked)
            // nor forgotten (that dequeues it).
            if (const auto it = members_.find(id); it != members_.end()) {
                batch.members.push_back(it->second.member);
            }
        }
        batch.removed = std::move(watcher.removed);
        watcher.queue.clear();
        watcher.queued.clear();
        watcher.removed.clear();
        watcher.removed_set.clear();
        return batch;
    }
    batch.snapshot = true;
    batch.resync = std::exchange(watcher.resync, false);
    watcher.snapshot_due = false;
    PruneEndedLocked();
    std::vector<const StatusMember*> in_scope;
    for (const auto& [id, record] : members_) {
        if (InScopeLocked(watcher.scope, record.member)) in_scope.push_back(&record.member);
    }
    // Live members first, top down; then the most recently ended. What a
    // bound leaves out is the oldest history.
    std::sort(in_scope.begin(), in_scope.end(), [](const StatusMember* a, const StatusMember* b) {
        if (a->ended.has_value() != b->ended.has_value()) return !a->ended.has_value();
        if (a->ended) {
            if (a->ended->at_unix_ms != b->ended->at_unix_ms) {
                return a->ended->at_unix_ms > b->ended->at_unix_ms;
            }
        } else {
            if (a->depth != b->depth) return a->depth < b->depth;
            if (a->opened_at_unix_ms != b->opened_at_unix_ms) {
                return a->opened_at_unix_ms < b->opened_at_unix_ms;
            }
        }
        return a->session_id < b->session_id;
    });
    if (in_scope.size() > limits_.snapshot) {
        batch.truncated = true;
        in_scope.resize(limits_.snapshot);
    }
    batch.members.reserve(in_scope.size());
    for (const StatusMember* member : in_scope) batch.members.push_back(*member);
    return batch;
}

std::unique_ptr<SessionStatusHub::Watch> SessionStatusHub::Open(StatusScope scope) {
    auto watcher = std::make_shared<Watcher>(std::move(scope));
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        watchers_.push_back(watcher);
    }
    return std::unique_ptr<Watch>(new Watch(shared_from_this(), std::move(watcher)));
}

void SessionStatusHub::Close(const std::shared_ptr<Watcher>& watcher) {
    const std::lock_guard<std::mutex> lock(mutex_);
    watchers_.erase(std::remove(watchers_.begin(), watchers_.end(), watcher), watchers_.end());
}

std::size_t SessionStatusHub::watcher_count() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return watchers_.size();
}

std::size_t SessionStatusHub::member_count() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return members_.size();
}

SessionStatusHub::Watch::~Watch() { hub_->Close(watcher_); }

std::optional<SessionStatusHub::Batch> SessionStatusHub::Watch::Next(
    std::chrono::milliseconds wait) {
    std::unique_lock<std::mutex> lock(hub_->mutex_);
    Watcher& watcher = *watcher_;
    const auto ready = [&watcher] {
        return watcher.snapshot_due || !watcher.queue.empty() || !watcher.removed.empty();
    };
    if (!watcher.cv.wait_for(lock, wait, ready)) return std::nullopt;
    return hub_->TakeLocked(watcher);
}

}  // namespace minimal::agent

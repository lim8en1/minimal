#include "checklist_hub.hpp"

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"

namespace minimal::checklist {

ChecklistHub::ChecklistHub(ChecklistStore& store, std::chrono::milliseconds heartbeat,
                           std::chrono::milliseconds debounce)
    : store_(store), heartbeat_(heartbeat), debounce_(debounce) {}

ChecklistHub::~ChecklistHub() { Shutdown(); }

bool ChecklistHub::AddSink(std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_ || sink == nullptr) return false;
        sinks_.push_back(std::move(sink));
        // Started here, not in the constructor: every member Run() touches
        // exists by now, and a server nobody subscribes to never pays for the
        // thread.
        if (!worker_.joinable()) worker_ = std::thread([this] { Run(); });
    }
    cv_.notify_all();  // a worker parked with no sinks wakes
    return true;
}

void ChecklistHub::MarkDirty(const std::string& session_id) {
    if (session_id.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_ || sinks_.empty()) return;
        dirty_.insert(session_id);
    }
    cv_.notify_all();
}

void ChecklistHub::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mtx_);
    sinks_.clear();
}

void ChecklistHub::Run() {
    std::unique_lock<std::mutex> lock(mtx_);
    while (!stop_) {
        // With every subscriber gone there is nobody to heartbeat: park until
        // one subscribes (MarkDirty records nothing meanwhile).
        cv_.wait(lock, [this] { return stop_ || !sinks_.empty(); });
        if (stop_) break;
        cv_.wait_for(lock, heartbeat_, [this] { return stop_ || !dirty_.empty(); });
        if (stop_) break;

        std::vector<std::string> payloads;
        if (dirty_.empty()) {
            payloads.push_back(R"({"type":"heartbeat"})");
        } else {
            // Debounce: a round of tool calls lands as a burst (set, then
            // updates) -- let it settle so each session loads once.
            cv_.wait_for(lock, debounce_, [this] { return stop_; });
            if (stop_) break;
            std::set<std::string> dirty = std::move(dirty_);
            dirty_.clear();
            lock.unlock();

            for (const auto& id : dirty) {
                try {
                    payloads.push_back(nlohmann::json({{"type", "checklist"},
                                                       {"session_id", id},
                                                       {"items", ItemsJson(store_.Load(id))}})
                                           .dump());
                } catch (const std::exception& error) {
                    minimal::common::DefaultLogger().warn(
                        "checklist: pushing the list for session {} failed: {}", id,
                        error.what());
                }
            }
            lock.lock();
            if (stop_) break;
        }

        auto sinks = sinks_;
        lock.unlock();
        std::vector<plugins::PluginSubscriptionSink*> dead;
        for (const auto& sink : sinks) {
            for (const auto& payload : payloads) {
                if (!sink->Push(payload)) {
                    dead.push_back(sink.get());
                    break;
                }
            }
        }
        lock.lock();
        if (!dead.empty()) {
            std::erase_if(sinks_, [&dead](const auto& sink) {
                return std::find(dead.begin(), dead.end(), sink.get()) != dead.end();
            });
        }
    }
}

SweepResult SweepOrphanedLists(ChecklistStore& store, agent::SessionSupportService* sessions) {
    SweepResult result;
    if (sessions == nullptr || !store.available()) return result;
    std::vector<std::string> orphans;
    try {
        const std::vector<std::string> stored = store.SessionIds();
        if (stored.empty()) return result;
        agent::SessionListQuery query;
        query.live_only = false;  // every stored session, subagents included
        std::set<std::string> known;
        for (auto& row : sessions->ListSessions(query)) known.insert(std::move(row.session_id));
        // No session listed while one is being created: no answer, not
        // "every list is an orphan" -- asked again with the next session.
        if (known.empty()) {
            result.retry = true;
            return result;
        }
        for (const auto& id : stored) {
            if (!known.contains(id)) orphans.push_back(id);
        }
    } catch (const std::exception& error) {
        minimal::common::DefaultLogger().warn(
            "checklist: sweeping the lists of deleted sessions failed (tried again with the next "
            "session): {}",
            error.what());
        result.retry = true;
        return result;
    }
    for (const auto& id : orphans) {
        if (store.Remove(id)) {
            result.swept.push_back(id);
        } else {
            result.retry = true;  // left behind: the next session tries again
        }
    }
    if (!result.swept.empty()) {
        minimal::common::DefaultLogger().info(
            "checklist: removed {} list(s) of sessions that no longer exist", result.swept.size());
    }
    return result;
}

void ChecklistHubOwner::OnSessionCreated(const agent::SessionInfo& /*info*/) {
    if (swept_ || services_ == nullptr) return;
    auto* sessions = static_cast<agent::SessionSupportService*>(
        services_->Find(agent::kSessionSupportServiceName));
    auto result = SweepOrphanedLists(store_, sessions);
    swept_ = !result.retry;
    for (const auto& id : result.swept) hub_.MarkDirty(id);
}

void ChecklistHubOwner::OnSessionDeleted(const std::string& session_id) {
    store_.Remove(session_id);
    // Subscribers hold the list too: MarkDirty pushes it, now empty.
    hub_.MarkDirty(session_id);
}

}  // namespace minimal::checklist

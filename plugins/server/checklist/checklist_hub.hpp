#pragma once

// The push side of the checklist data path: every live PluginSubscribe
// "changes" stream (checklist-view's segment and panel) is a sink here, and
// the tool marks a session dirty after every successful write. A worker
// coalesces the dirty set, loads each dirty session's list ONCE, and pushes
// it to every sink -- replacing a per-client 3 s poll of get + list.
//
// WIRE (JSON, one object per push):
//   {"type": "checklist", "session_id": ..., "items": [{id,text,status}]}
//                                    items [] = cleared (authoritative)
//   {"type": "heartbeat"}            every heartbeat interval while idle
// The stream is session-agnostic -- the subscriber filters -- so a tab switch
// never needs a new subscription.
//
// HEARTBEATS ARE LOAD-BEARING: the client can only end a subscription from
// its payload callback, so an idle stream would pin the subscriber's
// teardown until the model next touched a list. The heartbeat bounds it.
//
// THREADING/LIFETIME: MarkDirty is a set insert and a notify (the tool never
// waits on subscribers). The worker starts on the first AddSink, so a server
// nobody subscribes to runs no thread. Shutdown() joins it and must run
// before PluginStorage goes away: ChecklistHubOwner calls it from the
// observer registry's teardown.

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "checklist_store.hpp"
#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/policy.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "policy.hpp"

namespace minimal::checklist {

class ChecklistHub {
public:
    // `store` is borrowed; process lifetime.
    explicit ChecklistHub(ChecklistStore& store,
                          std::chrono::milliseconds heartbeat = plugins::kSubscriptionHeartbeat,
                          std::chrono::milliseconds debounce = kPushDebounce);
    ~ChecklistHub();

    ChecklistHub(const ChecklistHub&) = delete;
    ChecklistHub& operator=(const ChecklistHub&) = delete;

    // False when the sink was refused (null, or the hub has shut down).
    bool AddSink(std::shared_ptr<plugins::PluginSubscriptionSink> sink);

    // Cheap, and a no-op while nobody is subscribed.
    void MarkDirty(const std::string& session_id);

    // Idempotent. Later AddSink calls are refused (the sink is dropped).
    void Shutdown();

private:
    void Run();

    ChecklistStore& store_;
    std::chrono::milliseconds heartbeat_;
    std::chrono::milliseconds debounce_;

    std::mutex mtx_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::set<std::string> dirty_;
    std::vector<std::shared_ptr<plugins::PluginSubscriptionSink>> sinks_;
    std::thread worker_;
};

// The backstop for a dropped OnSessionDeleted (core drops notifications when
// its queue is full): removes the lists of sessions `sessions` no longer
// lists, and returns their ids. The stored ids are read BEFORE the listing,
// so a session created meanwhile -- listed, or with no list yet -- is never
// swept. An empty listing is no answer (a host that cannot list) and sweeps
// nothing; so does a null service. A listing that throws sweeps nothing and
// asks for `retry`; so does a list that cannot be removed, left out of
// `swept`.
struct SweepResult {
    std::vector<std::string> swept;
    bool retry = false;
};
SweepResult SweepOrphanedLists(ChecklistStore& store, agent::SessionSupportService* sessions);

// All-default observer whose destructor is the hub's teardown hook.
// Also the plugin's session observer: a deleted session's list goes with it
// (a list survives the session's end, so a resume keeps it; a deleted
// session has nothing left to resume), and its subscribers are told. The
// first session created runs SweepOrphanedLists once: by then the server is
// up and the session service answers.
class ChecklistHubOwner : public agent::SessionObserver {
public:
    // `services` may be null (no sweep); the service is looked up lazily.
    ChecklistHubOwner(ChecklistHub& hub, ChecklistStore& store,
                      plugins::ServiceRegistry* services = nullptr)
        : hub_(hub), store_(store), services_(services) {}
    ~ChecklistHubOwner() override { hub_.Shutdown(); }

    void OnSessionCreated(const agent::SessionInfo& /*info*/) override;
    void OnSessionDeleted(const std::string& session_id) override;

private:
    ChecklistHub& hub_;
    ChecklistStore& store_;
    plugins::ServiceRegistry* services_;
    // Observer callbacks run on one thread: no lock.
    bool swept_ = false;
};

}  // namespace minimal::checklist

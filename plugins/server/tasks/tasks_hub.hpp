#pragma once

// The push side of the tasks data path (checklist_hub.hpp's shape): every
// live PluginSubscribe "changes" stream is a sink here, and the observer
// marks a session dirty after every change to its tasks. A worker coalesces
// the dirty set, lists each dirty session ONCE, and pushes it to every sink.
//
// WIRE (JSON, one object per push):
//   {"type": "tasks", "session_id": ..., "tasks": [TaskJson...]}
//                                    tasks [] = none left (authoritative)
//   {"type": "heartbeat"}            every heartbeat interval while idle
// Session-agnostic -- the subscriber filters -- so a tab switch never needs a
// new subscription. Pushes happen on state changes only: a running task's
// elapsed_ms is as of the push, and the consumer advances it itself.
//
// HEARTBEATS ARE LOAD-BEARING: the client can only end a subscription from
// its payload callback; the heartbeat bounds its teardown.
//
// THREADING/LIFETIME: MarkDirty is a set insert and a notify (the observer
// never waits on subscribers). The worker starts on the first AddSink.
// Shutdown() joins it: TasksObserver's destructor calls it from the observer
// registry's teardown, while the index it reads is still alive.

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/policy.hpp"
#include "policy.hpp"
#include "task_index.hpp"

namespace minimal::tasks {

class TasksHub {
public:
    // `index` is borrowed; process lifetime.
    explicit TasksHub(const TaskIndex& index,
                      std::chrono::milliseconds heartbeat = plugins::kSubscriptionHeartbeat,
                      std::chrono::milliseconds debounce = kPushDebounce);
    ~TasksHub();

    TasksHub(const TasksHub&) = delete;
    TasksHub& operator=(const TasksHub&) = delete;

    // False when refused: after Shutdown, or a null sink.
    bool AddSink(std::shared_ptr<plugins::PluginSubscriptionSink> sink);

    // Cheap, and a no-op while nobody is subscribed.
    void MarkDirty(const std::string& session_id);

    // Idempotent. Later AddSink calls are refused (the sink is dropped).
    void Shutdown();

private:
    void Run();

    const TaskIndex& index_;
    std::chrono::milliseconds heartbeat_;
    std::chrono::milliseconds debounce_;

    std::mutex mtx_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::set<std::string> dirty_;
    std::vector<std::shared_ptr<plugins::PluginSubscriptionSink>> sinks_;
    std::thread worker_;
};

}  // namespace minimal::tasks

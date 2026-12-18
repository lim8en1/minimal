#pragma once

// tasks-view's one data path (checklist_feed.hpp's design, over the tasks
// server plugin): a background worker holding a single PluginSubscribe
// "changes" stream (plugins/server/tasks/tasks_hub.hpp) and caching each
// session's tasks. The {tasks} segment and the panel only ever read that
// cache (the StatusSegment "cheap, never block" contract).
//
// THE STREAM is session-agnostic: every change arrives as a push of that
// session's whole task list (plus a heartbeat while idle). Pushes are
// authoritative -- an empty list clears the entry. Sessions the stream has
// not pushed since this client subscribed (open tabs idle the whole time,
// the focus hint) are SEEDED with one filtered `list {"session_ids":[...]}`
// call from inside the payload callback. A failed seed is retried no sooner
// than `poll_interval`.
//
// ELAPSED TIME: the server pushes on state changes only, so a running task's
// elapsed_ms is as of its push. Each entry records when it arrived (this
// client's steady clock -- never the server's, which may be skewed) and
// Session() advances running tasks by the time since.
//
// FALLBACK: a failed or ended stream marks every cached entry stale, then
// polls the open tabs' lists every `poll_interval` for the fallback period
// before subscribing again; consecutive failures back off up to
// `max_fallback_period`.
//
// TEARDOWN: the subscription can only end from its payload callback, so
// Stop() waits for the next payload -- bounded by the server's heartbeat --
// or for one in-flight PluginCall. Bounded either way; never detached.

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/background_poller.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/render.hpp"
#include "tasks_model.hpp"

namespace minimal::tasks_view {

namespace plugins = minimal::client::plugins;

class TasksFeed : private plugins::BackgroundPoller {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    struct Timing {
        std::chrono::milliseconds poll_interval = minimal::client::kPluginFeedPollInterval;
        std::chrono::milliseconds fallback_period = minimal::client::kPluginFeedFallbackPeriod;
        std::chrono::milliseconds max_fallback_period = minimal::client::kPluginFeedMaxFallbackPeriod;
        // Elapsed-time advancement's clock; injectable for tests.
        Clock now = [] { return std::chrono::steady_clock::now(); };
    };

    // Borrowed; either may be null. No ClientApi: nothing ever fills. No
    // FocusProvider: only the focus hint's session is seeded or polled.
    TasksFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, Timing timing);
    explicit TasksFeed(plugins::ClientApi* api, plugins::FocusProvider* focus = nullptr)
        : TasksFeed(api, focus, Timing{}) {}
    // The host's repaint request, called after new data lands -- outside the
    // feed's lock. Optional.
    void SetHostUi(plugins::HostUi* ui) { ui_.store(ui, std::memory_order_release); }
    ~TasksFeed();

    TasksFeed(const TasksFeed&) = delete;
    TasksFeed& operator=(const TasksFeed&) = delete;

    // The {tasks} segment's text for the session ("" when nothing runs or
    // nothing is known), stale-marked when the stream is down. Also the focus
    // hint.
    std::string SegmentText(const std::string& focused_session_id) const;
    // The focus hint, pushed (an Observer's OnFocusChanged).
    void SetFocus(const std::string& session_id) const;

    struct SessionSnapshot {
        std::vector<Task> tasks;  // running ones' elapsed_ms advanced to now
        bool known = false;       // false: nothing fetched yet
        bool stale = false;       // the stream is down; last-known tasks
    };
    SessionSnapshot Session(const std::string& session_id) const;

private:
    struct Entry {
        std::vector<Task> tasks;
        std::chrono::steady_clock::time_point received_at;
        bool stale = false;
    };

    void RunLoop();
    bool OnPayload(const std::string& json_payload);
    void Seed();
    void PollFallback(std::chrono::milliseconds period);
    // Every open tab's session plus the focus hint's. Calls the
    // FocusProvider, so never under mtx_.
    std::set<std::string> WantedSessions() const;
    // One filtered `list` call. nullopt: the call failed. Otherwise every
    // requested id maps to its tasks -- empty when the server had none.
    std::optional<std::map<std::string, std::vector<Task>>> FetchLists(
        const std::set<std::string>& session_ids) const;

    plugins::ClientApi* api_;
    plugins::FocusProvider* focus_;
    std::atomic<plugins::HostUi*> ui_{nullptr};
    void RequestRedraw() const {
        if (auto* ui = ui_.load(std::memory_order_acquire)) ui->RequestRedraw();
    }
    Timing timing_;

    // mtx_/cv_/stop_ live in BackgroundPoller -- see background_poller.hpp.
    mutable std::string focused_session_id_;
    mutable bool refresh_requested_ = false;
    std::map<std::string, Entry> cache_;
    std::chrono::steady_clock::time_point next_seed_at_{};
};

}  // namespace minimal::tasks_view

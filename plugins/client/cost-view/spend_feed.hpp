#pragma once

// The spend panel's data path: a background worker that fetches cost-tracker's
// "spend" report (one PluginCall) for the period the panel shows, and caches
// one report PER PERIOD so cycling back to a period shows it at once.
//
// ON DEMAND, NOT STREAMED. A report reads every stored session server-side,
// and nothing pushes one, so the feed asks only while the panel renders: Get()
// is the render path's read AND its request -- a missing report, or one older
// than `refresh`, wakes the worker. A hidden panel renders nothing and costs
// nothing. Get() reports when the shown report next falls due, so the panel
// asks the host for a frame then and the refresh happens with no other event.
//
// FAILURE: a failed call (a server without cost-tracker, transport loss, a
// refusal) keeps the last report on screen marked stale and retries after
// `retry`, doubling per consecutive failure up to `max_retry` -- the SDK feed
// policy TotalsFeed uses, so a server without the plugin is not hammered.
//
// TEARDOWN: Stop() waits for at most one in-flight PluginCall (bounded by the
// ClientApi's deadline); never detached (background_poller.hpp).

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "minimal/client/sdk/background_poller.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/render.hpp"
#include "policy.hpp"
#include "spend_model.hpp"

namespace minimal::client::cost_view {

namespace plugins = minimal::client::plugins;

class SpendFeed : private plugins::BackgroundPoller {
public:
    struct Timing {
        std::chrono::milliseconds refresh = kSpendRefreshInterval;
        std::chrono::milliseconds retry = client::kPluginFeedPollInterval;
        std::chrono::milliseconds max_retry = client::kPluginFeedMaxFallbackPeriod;
    };

    // Borrowed; may be null: nothing is ever fetched.
    SpendFeed(plugins::ClientApi* api, Timing timing);
    explicit SpendFeed(plugins::ClientApi* api) : SpendFeed(api, Timing{}) {}
    ~SpendFeed();

    SpendFeed(const SpendFeed&) = delete;
    SpendFeed& operator=(const SpendFeed&) = delete;

    // The host's repaint request, called after a fetch lands -- outside the
    // feed's lock. Optional.
    void SetHostUi(plugins::HostUi* ui) { ui_.store(ui, std::memory_order_release); }

    struct View {
        std::shared_ptr<const SpendSnapshot> snapshot;  // null: none yet
        bool stale = false;   // the last fetch failed; `snapshot` is older
        bool failed = false;  // the last fetch failed (with or without a snapshot)
        // Until the report falls due again (zero: a fetch is under way).
        std::chrono::milliseconds due_in{0};
    };

    // Never blocks. Wakes the worker when `period`'s report is missing or due.
    View Get(SpendPeriod period) const;

    // Every cached report falls due now: the panel opening asks afresh.
    void Refresh() const;

private:
    struct Entry {
        std::shared_ptr<const SpendSnapshot> snapshot;
        bool failed = false;
        int failures = 0;
        std::chrono::steady_clock::time_point due{};  // epoch: due at once
    };

    void RunLoop();
    std::shared_ptr<const SpendSnapshot> Fetch(SpendPeriod period) const;
    void RequestRedraw() const {
        if (auto* ui = ui_.load(std::memory_order_acquire)) ui->RequestRedraw();
    }

    plugins::ClientApi* api_;
    std::atomic<plugins::HostUi*> ui_{nullptr};
    Timing timing_;

    // mtx_/cv_/stop_ live in BackgroundPoller. mutable: Get() is the
    // render path's request.
    mutable std::map<SpendPeriod, Entry> cache_;
    mutable std::optional<SpendPeriod> requested_;  // the worker's next fetch
    mutable bool in_flight_ = false;
};

}  // namespace minimal::client::cost_view

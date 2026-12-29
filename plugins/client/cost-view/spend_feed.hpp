#pragma once

// The spend panel's data path: a background worker that fetches cost-tracker's
// "spend" report (one PluginCall) for the period and scope the panel shows,
// and caches one report PER PERIOD AND SCOPE so cycling back shows it at once.
// The project scope is this client's project directory (ClientApi::
// ProjectRoot), sent as the report's "project": the sessions started there or
// under it.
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
#include <cstdint>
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

// Every session, or this client's project tree.
enum class SpendScope { kAll, kProject };

struct SpendKey {
    SpendPeriod period = SpendPeriod::kDay;
    SpendScope scope = SpendScope::kAll;
    auto operator<=>(const SpendKey&) const = default;
};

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
        // Never fetched, and never will be: a project key with no project().
        // Nothing is retried, so nothing falls due (due_in stays zero).
        bool unavailable = false;
        // Until the report falls due again (zero: a fetch is under way).
        std::chrono::milliseconds due_in{0};
    };

    // Never blocks. Wakes the worker when `key`'s report is missing or due.
    // A project key with no project() never fetches and reports unavailable.
    View Get(SpendKey key) const;

    // This client's project directory, read once at construction; "" when
    // the host knows none (the panel then offers no project scope).
    const std::string& project() const { return project_; }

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
    std::shared_ptr<const SpendSnapshot> Fetch(SpendKey key) const;
    void RequestRedraw() const {
        if (auto* ui = ui_.load(std::memory_order_acquire)) ui->RequestRedraw();
    }

    plugins::ClientApi* api_;
    std::string project_;
    std::atomic<plugins::HostUi*> ui_{nullptr};
    Timing timing_;

    // mtx_/cv_/stop_ live in BackgroundPoller. mutable: Get() is the
    // render path's request.
    mutable std::map<SpendKey, Entry> cache_;
    mutable std::optional<SpendKey> requested_;  // the worker's next fetch
    mutable bool in_flight_ = false;
    // Bumped by Refresh(): a fetch out across one answers for the report
    // before it, so its landing leaves the entry due rather than fresh.
    mutable std::uint64_t refreshes_ = 0;
};

}  // namespace minimal::client::cost_view

#include "spend_feed.hpp"

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"

namespace minimal::client::cost_view {

namespace {

constexpr char kPluginName[] = "cost-tracker";
constexpr char kMethod[] = "spend";

}  // namespace

SpendFeed::SpendFeed(plugins::ClientApi* api, Timing timing)
    : api_(api), project_(api != nullptr ? api->ProjectRoot() : std::string()), timing_(timing) {
    // Constructor BODY, not an initializer -- see background_poller.hpp.
    // Deferred to the first Get(): the panel may never open.
    Defer([this] { RunLoop(); });
}

SpendFeed::~SpendFeed() {
    // Explicit: see background_poller.hpp's TEARDOWN note.
    Stop();
}

SpendFeed::View SpendFeed::Get(SpendKey key) const {
    if (key.scope == SpendScope::kProject && project_.empty()) {
        View none;
        none.unavailable = true;
        return none;
    }
    EnsureStarted();
    const auto now = std::chrono::steady_clock::now();
    bool wake = false;
    View view;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        Entry& entry = cache_[key];
        const bool due = now >= entry.due;
        if (due && !in_flight_ && api_ != nullptr) {
            requested_ = key;
            in_flight_ = true;
            wake = true;
        }
        view.snapshot = entry.snapshot;
        view.failed = entry.failed;
        view.stale = entry.failed && entry.snapshot != nullptr;
        view.due_in = due ? std::chrono::milliseconds{0}
                          : std::chrono::ceil<std::chrono::milliseconds>(entry.due - now);
    }
    if (wake) cv_.notify_all();
    return view;
}

void SpendFeed::Refresh() const {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& [key, entry] : cache_) entry.due = {};
    ++refreshes_;
}

void SpendFeed::RunLoop() {
    if (api_ == nullptr) return;   // nothing can ever fill; Stop() just joins
    std::unique_lock<std::mutex> lock(mtx_);
    for (;;) {
        cv_.wait(lock, [this] { return stop_ || requested_.has_value(); });
        if (stop_) return;
        const SpendKey key = *requested_;
        requested_.reset();
        const std::uint64_t asked_at = refreshes_;
        lock.unlock();
        auto snapshot = Fetch(key);
        lock.lock();
        if (stop_) return;
        Entry& entry = cache_[key];
        const auto now = std::chrono::steady_clock::now();
        if (snapshot != nullptr) {
            entry.snapshot = std::move(snapshot);
            entry.failed = false;
            entry.failures = 0;
            // A Refresh() while it was out (the panel opening) wants a
            // report from after it: due again at once.
            entry.due = refreshes_ != asked_at ? std::chrono::steady_clock::time_point{}
                                               : now + timing_.refresh;
        } else {
            entry.failed = true;
            ++entry.failures;
            auto wait = timing_.retry;
            for (int i = 1; i < entry.failures && wait < timing_.max_retry; ++i) wait *= 2;
            entry.due = now + std::min(wait, timing_.max_retry);
            if (entry.failures == 1 || entry.failures % kPluginFeedLogEveryNthFailure == 0) {
                common::DefaultLogger().warn("cost-view: spend report failed {} time(s)",
                                             entry.failures);
            }
        }
        in_flight_ = false;
        lock.unlock();
        RequestRedraw();   // outside mtx_: the host's seam is host code
        lock.lock();
    }
}

std::shared_ptr<const SpendSnapshot> SpendFeed::Fetch(SpendKey key) const {
    nlohmann::json payload{{"by", SpendPeriodName(key.period)}};
    if (key.scope == SpendScope::kProject) payload["project"] = project_;
    // A throw from the seam would end this thread and, uncaught, the client:
    // a failed fetch, retried like any other (TotalsFeed's rule).
    std::optional<std::string> response;
    try {
        response = api_->PluginCall(kPluginName, kMethod, payload.dump());
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("cost-view: spend call threw: {}", error.what());
    } catch (...) {
        common::DefaultLogger().warn("cost-view: spend call threw");
    }
    if (!response.has_value()) return nullptr;   // refused, no such method, or transport
    auto snapshot = ParseSpend(*response);
    if (!snapshot.has_value()) return nullptr;
    return std::make_shared<const SpendSnapshot>(std::move(*snapshot));
}

}  // namespace minimal::client::cost_view

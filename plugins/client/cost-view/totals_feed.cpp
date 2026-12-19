#include "totals_feed.hpp"

#include <algorithm>
#include <set>
#include <utility>

#include "cost_view_format.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::client::cost_view {

namespace {

constexpr char kPluginName[] = "cost-tracker";
constexpr char kMethod[] = "totals";

}  // namespace

TotalsFeed::TotalsFeed(plugins::ClientApi* api, Timing timing)
    : api_(api), timing_(timing) {
    // Constructor BODY, not an initializer -- see background_poller.hpp.
    Start([this] { RunLoop(); });
}

TotalsFeed::~TotalsFeed() {
    // Explicit, not left to ~BackgroundPoller(): see background_poller.hpp's
    // TEARDOWN note for why the derived destructor must call Stop() itself.
    Stop();
}

void TotalsFeed::SetFocus(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mtx_);
    if (session_id == focused_session_id_) return;
    focused_session_id_ = session_id;
    refresh_requested_ = true;
    cv_.notify_all();
}

void TotalsFeed::Forget(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (session_id != focused_session_id_) cache_.erase(session_id);
}

std::string TotalsFeed::Render(const std::string& focused_session_id, TotalsField field) const {
    SetFocus(focused_session_id);
    std::lock_guard<std::mutex> lock(mtx_);
    const auto it = cache_.find(focused_session_id);
    if (it == cache_.end()) return {};
    const std::string& text = field == TotalsField::kCost ? it->second.cost : it->second.detail;
    if (text.empty() || !it->second.stale) return text;
    return text + kStaleSuffix;
}

void TotalsFeed::RunLoop() {
    if (api_ == nullptr) return;   // nothing can ever fill; Stop() just joins
    int stream_failures = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return;
        }
        bool delivered = false;
        api_->PluginSubscribe(kPluginName, kMethod, "{}",
                              [this, &delivered](const std::string& payload) {
                                  delivered = true;
                                  return OnPayload(payload);
                              });
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return;
            // Whatever ended the stream, nothing cached is being kept
            // current any more.
            for (auto& [id, entry] : cache_) entry.stale = true;
        }
        // A stream that delivered anything was a live one: its loss starts a
        // fresh outage. One that never delivered is the same outage going
        // on (a server without cost-tracker), and backs off.
        stream_failures = delivered ? 1 : stream_failures + 1;
        if (stream_failures == 1) {
            common::DefaultLogger().warn("cost-view: totals stream unavailable; polling instead");
        }
        auto period = timing_.fallback_period;
        for (int i = 1; i < stream_failures && period < timing_.max_fallback_period; ++i) {
            period *= 2;
        }
        PollFallback(std::min(period, timing_.max_fallback_period));
    }
}

bool TotalsFeed::OnPayload(const std::string& json_payload) {
    nlohmann::json message;
    try {
        message = nlohmann::json::parse(json_payload);
    } catch (const std::exception&) {
        // Malformed push: skip it, but still run the seed check below.
    }
    const std::string type =
        message.is_object() ? SafeValue<std::string>(message, "type", "") : std::string();

    std::string focused;
    bool seed = false;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_) return false;
        if (type == "totals") {
            const auto session_id = SafeValue<std::string>(message, "session_id", "");
            if (!session_id.empty()) ApplyLocked(session_id, message);
        }
        focused = focused_session_id_;
        refresh_requested_ = false;
        if (!focused.empty()) {
            const auto it = cache_.find(focused);
            seed = it == cache_.end() || it->second.stale ||
                   (it->second.seed_backoff.count() > 0 &&
                    std::chrono::steady_clock::now() >= it->second.seed_retry_at);
        }
    }

    if (seed) {
        const auto totals = Fetch(focused);
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_) return false;
        if (totals.has_value()) {
            ApplyLocked(focused, *totals);
        } else {
            // Nothing recorded yet (the server refuses "totals" for a
            // session with no turns) or the call failed -- the two look
            // alike. An empty entry, asked again after a growing wait: a
            // failure heals, an empty session costs a call per backoff
            // rather than per heartbeat. The stream's pushes fill it once the
            // session spends anything.
            const auto previous = cache_.find(focused);
            const auto backoff =
                previous == cache_.end() || previous->second.seed_backoff.count() == 0
                    ? timing_.poll_interval
                    : std::min(previous->second.seed_backoff * 2, timing_.max_fallback_period);
            Entry entry;
            entry.seed_backoff = backoff;
            entry.seed_retry_at = std::chrono::steady_clock::now() + backoff;
            cache_[focused] = std::move(entry);
        }
    }
    RequestRedraw();   // outside mtx_: the host's seam is host code
    return true;
}

void TotalsFeed::PollFallback(std::chrono::milliseconds period) {
    const auto deadline = std::chrono::steady_clock::now() + period;
    int failures = 0;
    std::unique_lock<std::mutex> lock(mtx_);
    while (!stop_ && std::chrono::steady_clock::now() < deadline) {
        const std::string session_id = focused_session_id_;
        refresh_requested_ = false;
        if (!session_id.empty()) {
            lock.unlock();
            const auto totals = Fetch(session_id);
            lock.lock();
            if (stop_) return;
            if (totals.has_value()) {
                failures = 0;
                ApplyLocked(session_id, *totals);
                lock.unlock();
                RequestRedraw();   // outside mtx_
                lock.lock();
                if (stop_) return;
            } else {
                if (const auto it = cache_.find(session_id); it != cache_.end()) {
                    it->second.stale = true;
                }
                if (++failures == 1 || failures % kPluginFeedLogEveryNthFailure == 0) {
                    common::DefaultLogger().warn("cost-view: totals poll failed {} time(s)",
                                                 failures);
                }
            }
        }
        auto wait = timing_.poll_interval;
        for (int i = 1; i < failures && wait < timing_.max_fallback_period; ++i) wait *= 2;
        wait = std::min(wait, timing_.max_fallback_period);
        const auto wake = std::min(deadline, std::chrono::steady_clock::now() + wait);
        cv_.wait_until(lock, wake, [this] { return stop_ || refresh_requested_; });
    }
}

void TotalsFeed::ApplyLocked(const std::string& session_id, const nlohmann::json& totals) {
    Entry entry;
    entry.cost = FormatTotals(totals).value_or("");
    entry.detail = FormatTokenDetail(totals).value_or("");
    cache_[session_id] = std::move(entry);
}

std::optional<nlohmann::json> TotalsFeed::Fetch(const std::string& session_id) const {
    const nlohmann::json payload{{"session_id", session_id}};
    const auto response = api_->PluginCall(kPluginName, kMethod, payload.dump());
    if (!response.has_value()) return std::nullopt;   // refused, unknown session, or transport
    try {
        return nlohmann::json::parse(*response);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace minimal::client::cost_view

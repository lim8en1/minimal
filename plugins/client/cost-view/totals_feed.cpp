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

TotalsFeed::TotalsFeed(plugins::ClientApi* api, Timing timing, plugins::FocusProvider* focus)
    : api_(api), focus_(focus), timing_(timing) {
    // Constructor BODY, not an initializer -- see background_poller.hpp.
    // Deferred to the first focus on a real session (SetFocus): with no
    // session there are no totals, and the subscription is not paid for
    // at every startup.
    Defer([this] { RunLoop(); });
}

TotalsFeed::~TotalsFeed() {
    // Explicit, not left to ~BackgroundPoller(): see background_poller.hpp's
    // TEARDOWN note for why the derived destructor must call Stop() itself.
    Stop();
}

void TotalsFeed::SetFocus(const std::string& session_id) const {
    if (!session_id.empty()) EnsureStarted();
    std::lock_guard<std::mutex> lock(mtx_);
    if (session_id == focused_session_id_) return;
    focused_session_id_ = session_id;
    refresh_requested_ = true;
    cv_.notify_all();
}

std::set<std::string> TotalsFeed::WantedSessions() const {
    std::set<std::string> wanted;
    if (focus_ != nullptr) {
        for (const auto& tab : focus_->Tabs()) {
            if (!tab.session_id.empty()) wanted.insert(tab.session_id);
        }
    }
    std::lock_guard<std::mutex> lock(mtx_);
    if (!focused_session_id_.empty()) wanted.insert(focused_session_id_);
    return wanted;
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
            fresh_stream_ = true;
        }
        bool delivered = false;
        // A throw from the seam ends this thread and, uncaught, the client:
        // contained as a failed stream, the polls carry on (SessionFeed's rule).
        SubscribeOutcome outcome = SubscribeOutcome::kError;
        try {
            outcome = api_->PluginSubscribe(kPluginName, kMethod, "{}",
                                            [this, &delivered](const std::string& payload) {
                                                delivered = true;
                                                return OnPayload(payload);
                                            });
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("cost-view: totals stream threw: {}", error.what());
        } catch (...) {
            common::DefaultLogger().warn("cost-view: totals stream threw");
        }
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return;
            // The host cancelled its subscriptions: its teardown, not an
            // outage to poll through (a blocking poll Stop() would wait on).
            if (outcome == SubscribeOutcome::kCancelled) return;
            // Whatever ended the stream, nothing cached is being kept
            // current any more.
            for (auto& [id, entry] : cache_) entry.stale = true;
        }
        // Said now: an idle screen would show the figure as live until
        // something else drew a frame.
        RequestRedraw();   // outside mtx_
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
        // A live stream lost is an outage: the poll that first answers after
        // a failed one ends the fallback, and the stream is taken again at
        // once rather than a period after the server came back (a tab's
        // reconnect brings a new one up within seconds). A stream that never
        // delivered waits the period out: its server may lack it.
        PollFallback(std::min(period, timing_.max_fallback_period), /*until_healed=*/delivered);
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
    // Read before the lock below: the provider is host code.
    const std::optional<std::set<std::string>> wanted =
        type == "heartbeat" && focus_ != nullptr ? std::optional(WantedSessions()) : std::nullopt;

    std::string focused;
    bool seed = false;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_) return false;
        if (std::exchange(fresh_stream_, false)) {
            for (auto& [id, entry] : cache_) {
                entry.seed_backoff = std::chrono::milliseconds{0};
                entry.seed_retry_at = {};
            }
        }
        if (type == "totals") {
            const auto session_id = SafeValue<std::string>(message, "session_id", "");
            if (!session_id.empty()) ApplyLocked(session_id, message);
        }
        // Every session the server's turns touch is pushed: without this
        // the cache held one entry per session ever pushed, for good.
        if (wanted.has_value()) {
            std::erase_if(cache_, [&](const auto& entry) {
                return !wanted->contains(entry.first) && entry.first != focused_session_id_;
            });
        }
        focused = focused_session_id_;
        refresh_requested_ = false;
        if (!focused.empty()) {
            // Stale figures kept through a failed seed wait out its backoff
            // like an empty entry does, not a call per heartbeat.
            const auto it = cache_.find(focused);
            seed = it == cache_.end() ||
                   (it->second.stale && it->second.seed_backoff.count() == 0) ||
                   (it->second.seed_backoff.count() > 0 &&
                    std::chrono::steady_clock::now() >= it->second.seed_retry_at);
        }
    }

    if (seed) {
        const auto totals = Fetch(focused);
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_) return false;
        if (!totals.has_value() || !ApplyLocked(focused, *totals)) {
            // Nothing recorded yet (the server refuses "totals" for a
            // session with no turns) or the call failed -- the two look
            // alike. Asked again after a growing wait: a failure heals, an
            // empty session costs a call per backoff rather than per
            // heartbeat. The stream's pushes fill it once the session spends
            // anything. Figures already held stay, marked stale: a failed
            // call is not "nothing spent".
            Entry& entry = cache_[focused];
            entry.seed_backoff = entry.seed_backoff.count() == 0
                                     ? timing_.poll_interval
                                     : std::min(entry.seed_backoff * 2,
                                                timing_.max_fallback_period);
            entry.seed_retry_at = std::chrono::steady_clock::now() + entry.seed_backoff;
            if (!entry.cost.empty() || !entry.detail.empty()) entry.stale = true;
        }
    }
    RequestRedraw();   // outside mtx_: the host's seam is host code
    return true;
}

void TotalsFeed::PollFallback(std::chrono::milliseconds period, bool until_healed) {
    const auto deadline = std::chrono::steady_clock::now() + period;
    int failures = 0;
    bool failed = false;  // a poll went unanswered: the outage was seen
    std::unique_lock<std::mutex> lock(mtx_);
    while (!stop_ && std::chrono::steady_clock::now() < deadline) {
        const std::string session_id = focused_session_id_;
        refresh_requested_ = false;
        if (!session_id.empty()) {
            lock.unlock();
            const auto totals = Fetch(session_id);
            lock.lock();
            if (stop_) return;
            // Whether the figures were live before this answer: a malformed
            // one marks them stale inside ApplyLocked, and that mark is drawn too.
            const auto held = cache_.find(session_id);
            const bool was_live = held != cache_.end() && !held->second.stale;
            if (totals.has_value() && ApplyLocked(session_id, *totals)) {
                failures = 0;
                lock.unlock();
                RequestRedraw();   // outside mtx_
                lock.lock();
                if (stop_) return;
                // Only after a failed poll: a server that answered all along
                // ended the stream itself, and is not re-subscribed in a loop.
                if (until_healed && failed) return;
            } else {
                failed = true;
                if (const auto it = cache_.find(session_id); it != cache_.end()) {
                    it->second.stale = true;
                }
                if (was_live) {
                    lock.unlock();
                    RequestRedraw();   // outside mtx_
                    lock.lock();
                    if (stop_) return;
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

bool TotalsFeed::ApplyLocked(const std::string& session_id, const nlohmann::json& totals) {
    // Only a readable turn count replaces the figures (turns: 0 clears them:
    // nothing spent). A body without one -- shape drift, a broken push --
    // says nothing about the session: the last good figures stay, marked
    // stale, as a failed call leaves them.
    const auto turns = totals.is_object() ? totals.find("turns") : totals.end();
    if (!totals.is_object() || turns == totals.end() || !turns->is_number_integer()) {
        if (const auto it = cache_.find(session_id); it != cache_.end()) {
            it->second.stale = true;
        }
        return false;
    }
    Entry entry;
    entry.cost = FormatTotals(totals).value_or("");
    entry.detail = FormatTokenDetail(totals).value_or("");
    cache_[session_id] = std::move(entry);
    return true;
}

std::optional<nlohmann::json> TotalsFeed::Fetch(const std::string& session_id) const {
    const nlohmann::json payload{{"session_id", session_id}};
    // Contained: the worker thread is the caller (see RunLoop).
    try {
        const auto response = api_->PluginCall(kPluginName, kMethod, payload.dump());
        if (!response.has_value()) return std::nullopt;   // refused, unknown session, or transport
        return nlohmann::json::parse(*response);
    } catch (const nlohmann::json::parse_error&) {
        return std::nullopt;   // a malformed answer: no figures, as before
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("cost-view: totals call failed: {}", error.what());
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace minimal::client::cost_view

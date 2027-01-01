#pragma once

// The data path every per-session plugin view shares (checklist-view's list,
// tasks-view's tasks): a background worker holding ONE PluginSubscribe
// "changes" stream to the paired server plugin and caching each session's
// items, so status segments and panels only ever read a cache (the
// StatusSegment "cheap, never block" contract) and a tab switch to a session
// already seen shows its items in the same frame.
//
// Extracted from checklist-view once tasks-view needed the same machinery
// verbatim; a plugin's own feed is now its wire description (Wire below) plus
// whatever it derives from a snapshot.
//
// THE SERVER CONTRACT (what the plugin's endpoint must offer):
//   subscribe "changes" -> {"type": <push_type>, "session_id": ..., <items>}
//                          per change (an empty item list is authoritative),
//                          and {"type": "heartbeat"} while idle -- the
//                          heartbeat is load-bearing: the subscription can
//                          only end from its payload callback.
//   call "list" {"session_ids": [...]}
//                       -> {<list_key>: [{"session_id": ..., <items>}, ...]}
//                          sessions without items may be absent.
// `parse` decodes <items> from a push or a list entry; nullopt = malformed
// (the cache is left alone, like a transport failure). A throw from it reads
// as malformed too: the worker logs it and goes on.
//
// SEEDING: sessions the stream has not pushed since this client subscribed
// (open tabs idle the whole time, the focus hint) are fetched with one
// filtered `list` call from inside the payload callback. A failed seed is
// retried no sooner than `poll_interval`.
//
// FALLBACK: a failed or ended stream marks every cached entry stale --
// rendered with a marker, never passed off as current -- then polls the open
// tabs' lists every `poll_interval` for the fallback period before
// subscribing again. Consecutive stream failures double the period up to
// `max_fallback_period`, and consecutive failed polls double the poll wait
// up to the same cap, so a server without the plugin is not hammered.
//
// EVICTION: on each heartbeat, sessions no open tab shows are dropped (only
// with a FocusProvider; without one entries are never evicted). So Session()
// keeps current only the open tabs' sessions and the SetFocus one; any other
// id it is asked for is dropped at the next heartbeat and not fetched again.
//
// REDRAW: on the stream, the host is asked for a frame only when the cache
// changed -- a heartbeat that changes nothing repaints nothing. So does the
// fallback poll: a frame for a poll that changed something, and one as soon
// as a lost stream marks the cache stale (before the first poll answers).
//
// STARTUP: the worker starts on the first SetFocus/Session call naming a
// session. Until a tab has one there is nothing to show, and a segment hidden
// by ui.json or a panel never opened costs neither a thread nor a stream.
//
// TEARDOWN: Stop() waits for the next payload (bounded by the server's
// heartbeat) or one in-flight PluginCall. Bounded either way; never detached
// (background_poller.hpp).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/background_poller.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::client::plugins {

template <typename Item>
class SessionFeed : private BackgroundPoller {
public:
    using Items = std::vector<Item>;
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    struct Wire {
        std::string plugin;     // the server plugin, e.g. "checklist"
        std::string push_type;  // the change push's "type"
        std::string list_key;   // the `list` answer's array member
        std::function<std::optional<Items>(const nlohmann::json&)> parse;
        std::string log_name;   // the client plugin, for log lines
    };

    struct Timing {
        std::chrono::milliseconds poll_interval = kPluginFeedPollInterval;
        std::chrono::milliseconds fallback_period = kPluginFeedFallbackPeriod;
        std::chrono::milliseconds max_fallback_period = kPluginFeedMaxFallbackPeriod;
        // Stamps each entry's arrival (Snapshot::received_at); injectable so
        // a consumer advancing time-based values can be tested exactly.
        Clock now = [] { return std::chrono::steady_clock::now(); };
    };

    struct Snapshot {
        Items items;
        std::chrono::steady_clock::time_point received_at{};
        bool known = false;  // false: nothing fetched yet
        // Last-known items, not kept current: the stream is down, or a change
        // to them did not parse.
        bool stale = false;
    };

    // Borrowed; either may be null. No ClientApi: nothing ever fills. No
    // FocusProvider: only the focus hint's session is seeded or polled.
    SessionFeed(ClientApi* api, FocusProvider* focus, Wire wire, Timing timing)
        : api_(api), focus_(focus), wire_(std::move(wire)), timing_(std::move(timing)) {
        // Constructor BODY, not an initializer -- see background_poller.hpp.
        // Deferred: the worker and its subscription start with the first
        // read for a real session (STARTUP below), not at plugin load.
        Defer([this] { RunLoop(); });
    }

    ~SessionFeed() {
        // Explicit: RunLoop reads this class's members, which are gone by the
        // time ~BackgroundPoller() runs.
        Stop();
    }

    SessionFeed(const SessionFeed&) = delete;
    SessionFeed& operator=(const SessionFeed&) = delete;

    // The host's repaint request, called after new data lands -- outside the
    // feed's lock. Optional: null means the data shows at the next frame
    // something else causes.
    void SetHostUi(HostUi* ui) { ui_.store(ui, std::memory_order_release); }

    // The focus hint: a changed session id wakes the fallback poller at once.
    // Render paths call it with the frame's own session id.
    void SetFocus(const std::string& session_id) const {
        if (!session_id.empty()) EnsureStarted();
        std::lock_guard<std::mutex> lock(mtx_);
        if (session_id == focused_session_id_) return;
        focused_session_id_ = session_id;
        refresh_requested_ = true;
        cv_.notify_all();
    }

    Snapshot Session(const std::string& session_id) const {
        if (!session_id.empty()) EnsureStarted();
        std::lock_guard<std::mutex> lock(mtx_);
        const auto it = cache_.find(session_id);
        if (it == cache_.end()) return {};
        return Snapshot{it->second.items, it->second.received_at, true, it->second.stale};
    }

private:
    struct Entry {
        Items items;
        std::chrono::steady_clock::time_point received_at{};
        bool stale = false;
    };

    void RequestRedraw() const {
        if (auto* ui = ui_.load(std::memory_order_acquire)) ui->RequestRedraw();
    }

    void RunLoop() {
        if (api_ == nullptr) return;  // nothing can ever fill; Stop() just joins
        int stream_failures = 0;
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mtx_);
                if (stop_) return;
            }
            bool delivered = false;
            SubscribeOutcome outcome = SubscribeOutcome::kError;
            try {
                outcome = api_->PluginSubscribe(wire_.plugin, "changes", "{}",
                                                [this, &delivered](const std::string& payload) {
                                                    delivered = true;
                                                    return OnPayload(payload);
                                                });
            } catch (const std::exception& error) {
                // Contained: an escape ends the worker thread, and with it
                // the client. Read as a failed stream.
                minimal::common::DefaultLogger().warn("{}: change stream threw: {}",
                                                      wire_.log_name, error.what());
            } catch (...) {
                minimal::common::DefaultLogger().warn("{}: change stream threw",
                                                      wire_.log_name);
            }
            bool marked = false;
            {
                std::lock_guard<std::mutex> lock(mtx_);
                if (stop_) return;
                // The host cancelled its subscriptions: its teardown, not an
                // outage to poll through.
                if (outcome == SubscribeOutcome::kCancelled) return;
                // Whatever ended the stream, nothing cached is kept current.
                for (auto& [id, entry] : cache_) {
                    marked = marked || !entry.stale;
                    entry.stale = true;
                }
            }
            // Drawn now: the first poll below blocks for up to its call's
            // deadline, and until then the old items read as current.
            if (marked) RequestRedraw();
            // A stream that delivered anything was a live one: its loss starts
            // a fresh outage. One that never delivered is the same outage
            // going on, and backs off.
            stream_failures = delivered ? 1 : stream_failures + 1;
            if (stream_failures == 1) {
                minimal::common::DefaultLogger().warn(
                    "{}: change stream unavailable; polling instead", wire_.log_name);
            }
            auto period = timing_.fallback_period;
            for (int i = 1; i < stream_failures && period < timing_.max_fallback_period; ++i) {
                period *= 2;
            }
            try {
                PollFallback(std::min(period, timing_.max_fallback_period));
            } catch (const std::exception& error) {
                minimal::common::DefaultLogger().warn("{}: list polling threw: {}",
                                                      wire_.log_name, error.what());
                RequestRedraw();
                // Not straight back into a stream that may throw again.
                std::unique_lock<std::mutex> lock(mtx_);
                cv_.wait_for(lock, timing_.poll_interval, [this] { return stop_; });
            } catch (...) {
                minimal::common::DefaultLogger().warn("{}: list polling threw",
                                                      wire_.log_name);
                RequestRedraw();
                // Not straight back into a stream that may throw again.
                std::unique_lock<std::mutex> lock(mtx_);
                cv_.wait_for(lock, timing_.poll_interval, [this] { return stop_; });
            }
        }
    }

    // wire_.parse, contained: a throw is a malformed payload.
    std::optional<Items> Parse(const nlohmann::json& payload) const {
        try {
            return wire_.parse(payload);
        } catch (const std::exception& error) {
            minimal::common::DefaultLogger().warn("{}: a payload did not parse: {}",
                                                  wire_.log_name, error.what());
        } catch (...) {
            // The plugin's code: a throw of another type ended the thread.
            minimal::common::DefaultLogger().warn("{}: a payload did not parse",
                                                  wire_.log_name);
        }
        return std::nullopt;
    }

    bool OnPayload(const std::string& json_payload) {
        nlohmann::json message;
        try {
            message = nlohmann::json::parse(json_payload);
        } catch (const std::exception&) {
            // Malformed push: skip it, but still run the seed check below.
        }
        const std::string type = message.is_object() && message.contains("type") &&
                                         message.at("type").is_string()
                                     ? message.at("type").get<std::string>()
                                     : std::string();

        bool changed = false;
        if (type == wire_.push_type && message.contains("session_id") &&
            message.at("session_id").is_string()) {
            if (auto items = Parse(message); items.has_value()) {
                const auto now = timing_.now();
                std::lock_guard<std::mutex> lock(mtx_);
                if (stop_) return false;
                cache_[message.at("session_id").get<std::string>()] =
                    Entry{std::move(*items), now, false};
                changed = true;
            } else {
                // A change whose items did not parse: what is cached is no
                // longer current. Stale, it is asked for again (Seed below).
                std::lock_guard<std::mutex> lock(mtx_);
                if (stop_) return false;
                const auto it = cache_.find(message.at("session_id").get<std::string>());
                if (it != cache_.end() && !it->second.stale) {
                    it->second.stale = true;
                    changed = true;
                }
            }
        }

        if (type == "heartbeat" && focus_ != nullptr) {
            // Evict closed tabs. The provider is host code: never call out
            // under our own lock.
            const auto wanted = WantedSessions();
            std::lock_guard<std::mutex> lock(mtx_);
            changed = std::erase_if(cache_, [&wanted](const auto& item) {
                          return !wanted.contains(item.first);
                      }) > 0 || changed;
        }

        changed = Seed() || changed;
        if (changed) RequestRedraw();  // outside mtx_: the host's seam is host code

        std::lock_guard<std::mutex> lock(mtx_);
        refresh_requested_ = false;
        return !stop_;
    }

    // True when it filled anything.
    bool Seed() {
        const auto wanted = WantedSessions();
        std::set<std::string> missing;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_ || std::chrono::steady_clock::now() < next_seed_at_) return false;
            for (const auto& id : wanted) {
                // Stale entries too: after a reconnect, whatever changed while
                // the stream was down is only visible by asking.
                const auto it = cache_.find(id);
                if (it == cache_.end() || it->second.stale) missing.insert(id);
            }
        }
        if (missing.empty()) return false;

        auto lists = FetchLists(missing);
        const auto now = timing_.now();
        std::lock_guard<std::mutex> lock(mtx_);
        if (!lists.has_value()) {
            next_seed_at_ = std::chrono::steady_clock::now() + timing_.poll_interval;
            return false;
        }
        next_seed_at_ = {};
        bool filled = false;
        for (auto& [id, items] : *lists) {
            // A push that landed while the call was in flight is newer than
            // this answer: keep it.
            const auto it = cache_.find(id);
            if (it != cache_.end() && !it->second.stale) continue;
            cache_[id] = Entry{std::move(items), now, false};
            filled = true;
        }
        return filled;
    }

    void PollFallback(std::chrono::milliseconds period) {
        const auto deadline = std::chrono::steady_clock::now() + period;
        int failures = 0;
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mtx_);
                if (stop_ || std::chrono::steady_clock::now() >= deadline) return;
                refresh_requested_ = false;
            }
            const auto wanted = WantedSessions();
            // A frame only for what a poll could have changed: with no
            // session wanted, a down stream repainted the TUI every interval.
            bool news = false;
            if (!wanted.empty()) {
                auto lists = FetchLists(wanted);
                const auto now = timing_.now();
                std::lock_guard<std::mutex> lock(mtx_);
                if (stop_) return;
                if (lists.has_value()) {
                    failures = 0;
                    news = true;
                    for (auto& [id, items] : *lists) cache_[id] = Entry{std::move(items), now, false};
                } else {
                    for (const auto& id : wanted) {
                        if (const auto it = cache_.find(id); it != cache_.end()) {
                            news = news || !it->second.stale;
                            it->second.stale = true;
                        }
                    }
                    if (++failures == 1 || failures % kPluginFeedLogEveryNthFailure == 0) {
                        minimal::common::DefaultLogger().warn("{}: list failed {} time(s)",
                                                              wire_.log_name, failures);
                    }
                }
            }
            if (news) RequestRedraw();  // outside mtx_

            auto wait = timing_.poll_interval;
            for (int i = 1; i < failures && wait < timing_.max_fallback_period; ++i) wait *= 2;
            wait = std::min(wait, timing_.max_fallback_period);
            std::unique_lock<std::mutex> lock(mtx_);
            cv_.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + wait),
                           [this] { return stop_ || refresh_requested_; });
        }
    }

    // Every open tab's session plus the focus hint's. Calls the
    // FocusProvider, so never under mtx_.
    std::set<std::string> WantedSessions() const {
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

    // One filtered `list` call. nullopt: the call failed or the answer is
    // malformed. Otherwise every requested id maps to its items -- empty when
    // the server had none.
    std::optional<std::map<std::string, Items>> FetchLists(
        const std::set<std::string>& session_ids) const {
        const nlohmann::json payload{{"session_ids", session_ids}};
        const auto response = api_->PluginCall(wire_.plugin, "list", payload.dump());
        if (!response.has_value()) return std::nullopt;  // refused or transport
        nlohmann::json body;
        try {
            body = nlohmann::json::parse(*response);
        } catch (const std::exception&) {
            return std::nullopt;
        }
        if (!body.is_object()) return std::nullopt;
        const auto entries = body.find(wire_.list_key);
        if (entries == body.end() || !entries->is_array()) return std::nullopt;

        std::map<std::string, Items> out;
        for (const auto& id : session_ids) out[id];  // absent from the answer = none
        for (const auto& entry : *entries) {
            if (!entry.is_object() || !entry.contains("session_id") ||
                !entry.at("session_id").is_string()) {
                return std::nullopt;  // shape violation: trust none of it
            }
            // A server that ignores the filter answers every session: keep
            // only what was asked for, and parse only that.
            const auto it = out.find(entry.at("session_id").template get<std::string>());
            if (it == out.end()) continue;
            auto items = Parse(entry);
            if (!items.has_value()) return std::nullopt;
            it->second = std::move(*items);
        }
        return out;
    }

    ClientApi* api_;
    FocusProvider* focus_;
    std::atomic<HostUi*> ui_{nullptr};
    Wire wire_;
    Timing timing_;

    // mtx_/cv_/stop_ live in BackgroundPoller -- see background_poller.hpp.
    mutable std::string focused_session_id_;
    mutable bool refresh_requested_ = false;
    std::map<std::string, Entry> cache_;
    std::chrono::steady_clock::time_point next_seed_at_{};
};

}  // namespace minimal::client::plugins

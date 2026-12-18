#include "tasks_feed.hpp"

#include <algorithm>
#include <utility>

#include "minimal/common/logger.hpp"
#include "policy.hpp"

namespace minimal::tasks_view {

namespace {

constexpr char kPluginName[] = "tasks";
constexpr char kStreamMethod[] = "changes";
constexpr char kStaleSuffix[] = " (stale)";

}  // namespace

TasksFeed::TasksFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, Timing timing)
    : api_(api), focus_(focus), timing_(std::move(timing)) {
    // Constructor BODY, not an initializer -- see background_poller.hpp.
    Start([this] { RunLoop(); });
}

TasksFeed::~TasksFeed() {
    // Explicit, not left to ~BackgroundPoller(): RunLoop reads this class's
    // members, which are gone by the time the base destructor runs.
    Stop();
}

void TasksFeed::SetFocus(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mtx_);
    if (session_id == focused_session_id_) return;
    focused_session_id_ = session_id;
    refresh_requested_ = true;
    cv_.notify_all();
}

std::string TasksFeed::SegmentText(const std::string& focused_session_id) const {
    SetFocus(focused_session_id);
    std::lock_guard<std::mutex> lock(mtx_);
    const auto it = cache_.find(focused_session_id);
    if (it == cache_.end()) return {};
    std::string text = FormatSegmentText(it->second.tasks);
    if (!text.empty() && it->second.stale) text += kStaleSuffix;
    return text;
}

TasksFeed::SessionSnapshot TasksFeed::Session(const std::string& session_id) const {
    const auto now = timing_.now();
    std::lock_guard<std::mutex> lock(mtx_);
    const auto it = cache_.find(session_id);
    if (it == cache_.end()) return {};
    SessionSnapshot snapshot{it->second.tasks, true, it->second.stale};
    const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - it->second.received_at)
                           .count();
    for (auto& task : snapshot.tasks) {
        if (task.state == State::Running && since > 0) task.elapsed_ms += since;
    }
    return snapshot;
}

void TasksFeed::RunLoop() {
    if (api_ == nullptr) return;  // nothing can ever fill; Stop() just joins
    int stream_failures = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return;
        }
        bool delivered = false;
        api_->PluginSubscribe(kPluginName, kStreamMethod, "{}",
                              [this, &delivered](const std::string& payload) {
                                  delivered = true;
                                  return OnPayload(payload);
                              });
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return;
            for (auto& [id, entry] : cache_) entry.stale = true;
        }
        // A stream that delivered anything was a live one: its loss starts a
        // fresh outage. One that never delivered is the same outage, backing
        // off.
        stream_failures = delivered ? 1 : stream_failures + 1;
        if (stream_failures == 1) {
            minimal::common::DefaultLogger().warn(
                "tasks-view: change stream unavailable; polling instead");
        }
        auto period = timing_.fallback_period;
        for (int i = 1; i < stream_failures && period < timing_.max_fallback_period; ++i) {
            period *= 2;
        }
        PollFallback(std::min(period, timing_.max_fallback_period));
    }
}

bool TasksFeed::OnPayload(const std::string& json_payload) {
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

    if (type == "tasks" && message.contains("session_id") &&
        message.at("session_id").is_string()) {
        if (auto tasks = ParseTasks(message); tasks.has_value()) {
            const auto now = timing_.now();
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return false;
            cache_[message.at("session_id").get<std::string>()] =
                Entry{std::move(*tasks), now, false};
        }
    }

    if (type == "heartbeat" && focus_ != nullptr) {
        // Evict closed tabs. The provider is host code: never call out under
        // our own lock.
        const auto wanted = WantedSessions();
        std::lock_guard<std::mutex> lock(mtx_);
        std::erase_if(cache_, [&wanted](const auto& item) { return !wanted.contains(item.first); });
    }

    Seed();
    RequestRedraw();  // outside mtx_: the host's seam is host code

    std::lock_guard<std::mutex> lock(mtx_);
    refresh_requested_ = false;
    return !stop_;
}

void TasksFeed::Seed() {
    const auto wanted = WantedSessions();
    std::set<std::string> missing;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_ || std::chrono::steady_clock::now() < next_seed_at_) return;
        for (const auto& id : wanted) {
            // Stale entries too: after a reconnect, whatever changed while the
            // stream was down is only visible by asking.
            const auto it = cache_.find(id);
            if (it == cache_.end() || it->second.stale) missing.insert(id);
        }
    }
    if (missing.empty()) return;

    auto lists = FetchLists(missing);
    const auto now = timing_.now();
    std::lock_guard<std::mutex> lock(mtx_);
    if (!lists.has_value()) {
        next_seed_at_ = std::chrono::steady_clock::now() + timing_.poll_interval;
        return;
    }
    next_seed_at_ = {};
    for (auto& [id, tasks] : *lists) {
        // A push that landed while the call was in flight is newer: keep it.
        const auto it = cache_.find(id);
        if (it != cache_.end() && !it->second.stale) continue;
        cache_[id] = Entry{std::move(tasks), now, false};
    }
}

void TasksFeed::PollFallback(std::chrono::milliseconds period) {
    const auto deadline = std::chrono::steady_clock::now() + period;
    int failures = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_ || std::chrono::steady_clock::now() >= deadline) return;
            refresh_requested_ = false;
        }
        const auto wanted = WantedSessions();
        if (!wanted.empty()) {
            auto lists = FetchLists(wanted);
            const auto now = timing_.now();
            std::lock_guard<std::mutex> lock(mtx_);
            if (stop_) return;
            if (lists.has_value()) {
                failures = 0;
                for (auto& [id, tasks] : *lists) cache_[id] = Entry{std::move(tasks), now, false};
            } else {
                for (const auto& id : wanted) {
                    if (const auto it = cache_.find(id); it != cache_.end()) {
                        it->second.stale = true;
                    }
                }
                if (++failures == 1 || failures % kLogEveryNthListFailure == 0) {
                    minimal::common::DefaultLogger().warn("tasks-view: list failed {} time(s)",
                                                          failures);
                }
            }
        }
        RequestRedraw();  // outside mtx_

        auto wait = timing_.poll_interval;
        for (int i = 1; i < failures && wait < timing_.max_fallback_period; ++i) wait *= 2;
        wait = std::min(wait, timing_.max_fallback_period);
        std::unique_lock<std::mutex> lock(mtx_);
        cv_.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + wait),
                       [this] { return stop_ || refresh_requested_; });
    }
}

std::set<std::string> TasksFeed::WantedSessions() const {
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

std::optional<std::map<std::string, std::vector<Task>>> TasksFeed::FetchLists(
    const std::set<std::string>& session_ids) const {
    const nlohmann::json payload{{"session_ids", session_ids}};
    const auto response = api_->PluginCall(kPluginName, "list", payload.dump());
    if (!response.has_value()) return std::nullopt;  // refused or transport
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(*response);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!body.is_object()) return std::nullopt;
    const auto sessions = body.find("sessions");
    if (sessions == body.end() || !sessions->is_array()) return std::nullopt;

    std::map<std::string, std::vector<Task>> out;
    for (const auto& id : session_ids) out[id];  // absent from the answer = no tasks
    for (const auto& entry : *sessions) {
        if (!entry.is_object() || !entry.contains("session_id") ||
            !entry.at("session_id").is_string()) {
            return std::nullopt;  // shape violation: trust none of it
        }
        auto tasks = ParseTasks(entry);
        if (!tasks.has_value()) return std::nullopt;
        const auto it = out.find(entry.at("session_id").get<std::string>());
        if (it != out.end()) it->second = std::move(*tasks);
    }
    return out;
}

}  // namespace minimal::tasks_view

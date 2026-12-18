#include "tasks_feed.hpp"

#include <chrono>
#include <utility>

namespace minimal::tasks_view {

namespace {

constexpr char kStaleSuffix[] = " (stale)";

TasksFeed::Feed::Wire MakeWire() {
    return {"tasks", "tasks", "sessions",
            [](const nlohmann::json& body) { return ParseTasks(body); }, "tasks-view"};
}

}  // namespace

TasksFeed::TasksFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, Timing timing)
    : now_(timing.now), feed_(api, focus, MakeWire(), std::move(timing)) {}

std::string TasksFeed::SegmentText(const std::string& focused_session_id) const {
    feed_.SetFocus(focused_session_id);
    const auto snapshot = feed_.Session(focused_session_id);
    std::string text = FormatSegmentText(snapshot.items);
    if (!text.empty() && snapshot.stale) text += kStaleSuffix;
    return text;
}

TasksFeed::SessionSnapshot TasksFeed::Session(const std::string& session_id) const {
    auto snapshot = feed_.Session(session_id);
    if (!snapshot.known) return {};
    const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now_() - snapshot.received_at)
                           .count();
    for (auto& task : snapshot.items) {
        if (task.state == State::Running && since > 0) task.elapsed_ms += since;
    }
    return SessionSnapshot{std::move(snapshot.items), true, snapshot.stale};
}

}  // namespace minimal::tasks_view

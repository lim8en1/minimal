#include "checklist_feed.hpp"

#include <utility>

namespace minimal::checklist_view {

namespace {

constexpr char kStaleSuffix[] = " (stale)";

ChecklistFeed::Feed::Wire MakeWire() {
    return {"checklist", "checklist", "checklists",
            [](const nlohmann::json& body) { return ParseItems(body); }, "checklist-view"};
}

}  // namespace

ChecklistFeed::ChecklistFeed(plugins::ClientApi* api, plugins::FocusProvider* focus,
                             Timing timing)
    : feed_(api, focus, MakeWire(), std::move(timing)) {}

std::string ChecklistFeed::SegmentText(const std::string& focused_session_id) const {
    feed_.SetFocus(focused_session_id);
    const auto snapshot = feed_.Session(focused_session_id);
    std::string text = FormatSegmentText(snapshot.items);
    if (!text.empty() && snapshot.stale) text += kStaleSuffix;
    return text;
}

ChecklistFeed::SessionSnapshot ChecklistFeed::Session(const std::string& session_id) const {
    auto snapshot = feed_.Session(session_id);
    return SessionSnapshot{std::move(snapshot.items), snapshot.known, snapshot.stale};
}

}  // namespace minimal::checklist_view
